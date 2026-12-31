/**
 * @file src/input.cpp
 * @brief Definitions for gamepad, keyboard, and mouse input handling.
 */
// Must be defined before any header includes cmath/math.h
#define _USE_MATH_DEFINES
#include <cstdint>
#ifdef _MSC_VER
// MSVC doesn't provide __builtin_add_overflow; emulate using wider arithmetic.
// All usages here are on types narrower than int, so int is wide enough.
template<typename T>
static inline bool msvc_add_overflow(T a, T b, T *result) {
  int wide = (int) a + (int) b;
  *result = (T) wide;
  return wide != (int) *result;
}
#  define __builtin_add_overflow(a, b, res) msvc_add_overflow(a, b, res)
#endif
extern "C" {
#include <moonlight-common-c/src/Input.h>
#include <moonlight-common-c/src/Limelight.h>
}

// standard includes
#include <algorithm>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstdlib>
#include <cstdio>  // snprintf（§SC-HID driver 0x05 統計格式化）
#include <mutex>
#include <cmath>
#include <list>
#include <string>
#include <thread>
#include <unordered_map>

// lib includes
#include <boost/endian/buffers.hpp>

// local includes
#include "config.h"
#include "globals.h"
#include "held_inputs.h"
#include "input.h"
#include "logging.h"
#include "platform/common.h"
#include "thread_pool.h"
#include "utility.h"
#ifdef _WIN32
#  include "platform/windows/sc_hid_driver/VipleSCHid.h"
#endif

// Win32 WHEEL_DELTA constant
#ifndef WHEEL_DELTA
constexpr int WHEEL_DELTA = 120;
#endif

using namespace std::literals;

namespace input {

  constexpr auto MAX_GAMEPADS = std::min((std::size_t) platf::MAX_GAMEPADS, sizeof(std::int16_t) * 8);
#define DISABLE_LEFT_BUTTON_DELAY ((thread_pool_util::ThreadPool::task_id_t) 0x01)
#define ENABLE_LEFT_BUTTON_DELAY nullptr

  constexpr auto VKEY_SHIFT = 0x10;
  constexpr auto VKEY_LSHIFT = 0xA0;
  constexpr auto VKEY_RSHIFT = 0xA1;
  constexpr auto VKEY_CONTROL = 0x11;
  constexpr auto VKEY_LCONTROL = 0xA2;
  constexpr auto VKEY_RCONTROL = 0xA3;
  constexpr auto VKEY_MENU = 0x12;
  constexpr auto VKEY_LMENU = 0xA4;
  constexpr auto VKEY_RMENU = 0xA5;

  enum class button_state_e {
    NONE,  ///< No button state
    DOWN,  ///< Button is down
    UP  ///< Button is up
  };

  template<std::size_t N>
  int alloc_id(std::bitset<N> &gamepad_mask) {
    for (int x = 0; x < gamepad_mask.size(); ++x) {
      if (!gamepad_mask[x]) {
        gamepad_mask[x] = true;
        return x;
      }
    }

    return -1;
  }

  template<std::size_t N>
  void free_id(std::bitset<N> &gamepad_mask, int id) {
    // VipleStream: §S.1 reject malformed gamepad id before bitset OOB write.
    if (id < 0 || static_cast<std::size_t>(id) >= gamepad_mask.size()) {
      BOOST_LOG(warning) << "free_id(): invalid gamepad id "sv << id;
      return;
    }
    gamepad_mask[id] = false;
  }

  typedef uint32_t key_press_id_t;

  key_press_id_t make_kpid(uint16_t vk, uint8_t flags) {
    return (key_press_id_t) vk << 8 | flags;
  }

  uint16_t vk_from_kpid(key_press_id_t kpid) {
    return kpid >> 8;
  }

  uint8_t flags_from_kpid(key_press_id_t kpid) {
    return kpid & 0xFF;
  }

  /**
   * @brief Convert a little-endian netfloat to a native endianness float.
   * @param f Netfloat value.
   * @return The native endianness float value.
   */
  float from_netfloat(netfloat f) {
    return boost::endian::endian_load<float, sizeof(float), boost::endian::order::little>(f);
  }

  /**
   * @brief Convert a little-endian netfloat to a native endianness float and clamps it.
   * @param f Netfloat value.
   * @param min The minimium value for clamping.
   * @param max The maximum value for clamping.
   * @return Clamped native endianess float value.
   */
  float from_clamped_netfloat(netfloat f, float min, float max) {
    // VipleStream: §S.2 std::clamp on NaN is UB (NaN < x is always false, so
    // the precondition !(value < min) && !(max < value) is violated). A NaN
    // can otherwise be smuggled into the platform touch / mouse APIs and crash
    // the driver. Snap NaN to min as a safe fallback.
    float v = from_netfloat(f);
    if (std::isnan(v)) {
      return min;
    }
    return std::clamp(v, min, max);
  }

  static task_pool_util::TaskPool::task_id_t key_press_repeat_id {};
  static std::unordered_map<key_press_id_t, bool> key_press {};
  // 用 Moonlight 的按鍵編號當索引（BUTTON_LEFT＝1 到 BUTTON_X2＝5），第 0 格不用。
  // §REVIEW-1223 U1：以前只有 5 格，X2 沒有記，斷線時不會放開（上游 Sunshine 3cf736e5）
  static std::array<std::uint8_t, BUTTON_X2 + 1> mouse_press {};

  static platf::input_t platf_input;
  static std::bitset<platf::MAX_GAMEPADS> gamepadMask {};

  void free_gamepad(platf::input_t &platf_input, int id) {
    platf::gamepad_update(platf_input, id, platf::gamepad_state_t {});
    platf::free_gamepad(platf_input, id);

    free_id(gamepadMask, id);
  }

  struct gamepad_t {
    gamepad_t():
        gamepad_state {},
        back_timeout_id {},
        id {-1},
        back_button_state {button_state_e::NONE} {
    }

    ~gamepad_t() {
      // 這裡不取消 back_timeout_id：延遲任務持有 input 的 shared_ptr，任務還在佇列時不會走到這個解構子；
      // 移除、重新配置、park 三條路徑各自已經取消。
      if (id >= 0) {
        task_pool.push([id = this->id]() {
          free_gamepad(platf_input, id);
        });
      }
    }

    platf::gamepad_state_t gamepad_state;

    thread_pool_util::ThreadPool::task_id_t back_timeout_id;

    int id;

    // When emulating the HOME button, we may need to artificially release the back button.
    // Afterwards, the gamepad state on sunshine won't match the state on Moonlight.
    // To prevent Sunshine from sending erroneous input data to the active application,
    // Sunshine forces the button to be in a specific state until the gamepad state matches that of
    // Moonlight once more.
    button_state_e back_button_state;

    /// 長按 BACK 換成的 HOME 還按著：這段時間收到的狀態都要帶著 HOME，不然下一個封包就把它放開了，遊戲來不及看到
    bool home_held = false;

    // §VR-PADMODE-SLOT（2026-11-05）：padmode 的虛擬 Xbox 手把要佔 XInput 第 0 格。
    // 頭盔的 client 會把 Steam Virtual Gamepad（28DE:11FF）回報成手把、session 一開始就佔走第 0 格，
    // 但它在 VR 裡從頭到尾不送輸入；只讀第一個手把的遊戲於是讀到一支靜止的手把，padmode 看起來完全沒反應。
    // padmode 開啟時把「從沒送過輸入」的 client 手把先拔掉（parked），等它真的送出非靜止的狀態才插回去。
    platf::gamepad_arrival_t arrival {};
    bool seen_input = false;
    bool parked = false;
  };

#ifdef _WIN32
  // §SC-HID-GATE：有幾個場次正在用（啟用著）虛擬 Steam Controller。最後一個結束時才停用裝置
  // §REVIEW-1215 R003：名額計數、啟用與停用必須在同一把鎖內完成，否則舊場次 release 之後、呼叫
  // SetEnabled(0) 之前，新場次可能先 SetEnabled(1) 並記下 ready，接著被舊場次停用掉。
  static std::mutex sc_hid_gate_mutex;
  static int sc_hid_gate_users {0};  // 受 sc_hid_gate_mutex 保護

  // 取得名額並在同一把鎖內啟用裝置。只有 SetEnabled(1) 成功（回傳 1 或 2）才保留名額；
  // 回傳值和 VipleSCHidSetEnabled 相同（1=已啟用、2=本來就啟用、0=失敗、-1=沒裝驅動）。
  static int sc_hid_gate_acquire_enable() {
    std::lock_guard<std::mutex> lock {sc_hid_gate_mutex};
    const int rc = VipleSCHidSetEnabled(1);
    if (rc == 1 || rc == 2) {
      ++sc_hid_gate_users;
    }
    return rc;
  }

  // 釋放一個名額；自己是最後一個使用者時在同一把鎖內停用裝置。
  // 回傳 true＝已呼叫 SetEnabled(0)（rc 帶回結果）；false＝還有其他場次在用，沒有動裝置。
  static bool sc_hid_gate_release(int &rc) {
    std::lock_guard<std::mutex> lock {sc_hid_gate_mutex};
    if (sc_hid_gate_users > 0) {
      --sc_hid_gate_users;
    }
    if (sc_hid_gate_users > 0) {
      return false;
    }
    rc = VipleSCHidSetEnabled(0);
    return true;
  }

  // 背景重試停用：只有沒有場次使用時才停用；有新場次接手就不要動裝置。
  // 回傳 false＝還有場次在用；true＝已呼叫 SetEnabled(0)（rc 帶回結果）。
  static bool sc_hid_gate_try_disable(int &rc) {
    std::lock_guard<std::mutex> lock {sc_hid_gate_mutex};
    if (sc_hid_gate_users > 0) {
      return false;
    }
    rc = VipleSCHidSetEnabled(0);
    return true;
  }

  // §SC-HID Round 1：把 driver 端 Feature 0x05 統計格式化成 10 s / final stats 的
  // drv 段。valid=false 時印 n/a 與 GetLastError（舊 driver 1.0.4.0 沒宣告 0x05
  // 會落到這裡；err=0 代表 poll 執行緒還沒讀過）。
  static std::string sc_hid_drv_stats_str(const VipleSCHidDrvStats &d, bool valid, unsigned long err) {
    if (!valid) {
      return "drv=n/a(err=" + std::to_string(err) + ")";
    }
    char buf[256];
    snprintf(buf, sizeof(buf),
             "drvSet=%u drvGet=%u drvGated=%u drvGetEvt=%u drvDelivered=%u drvZeroDrop=%u"
             " drvPending=%u drvReady=%u drvLastId=0x%02X drvRing=%u drvVer=%u.%u",
             (unsigned) d.setCount, (unsigned) d.getCount, (unsigned) d.getGated,
             (unsigned) d.getEvtPushed, (unsigned) d.delivered, (unsigned) d.zeroDropped,
             (unsigned) d.responsePending, (unsigned) d.responseReady,
             (unsigned) d.lastReportId, (unsigned) d.ringDepth,
             (unsigned) d.verMajor, (unsigned) d.verMinor);
    return buf;
  }
#endif

  struct input_t {
    // §LAT-2D：累計位移滑鼠（SS_MOUSE_MOVE_REL_CUM_MAGIC）的上一筆
    bool rel_cum_init = false;
    uint32_t rel_cum_seq = 0;
    int32_t rel_cum_x = 0;
    int32_t rel_cum_y = 0;

    enum shortkey_e {
      CTRL = 0x1,  ///< Control key
      ALT = 0x2,  ///< Alt key
      SHIFT = 0x4,  ///< Shift key
      SHORTCUT = CTRL | ALT | SHIFT  ///< Shortcut combination
    };

    input_t(
      safe::mail_raw_t::event_t<input::touch_port_t> touch_port_event,
      platf::feedback_queue_t feedback_queue
    ):
        shortcutFlags {},
        gamepads(MAX_GAMEPADS),
        client_context {platf::allocate_client_input_context(platf_input)},
        touch_port_event {std::move(touch_port_event)},
        feedback_queue {std::move(feedback_queue)},
        mouse_left_button_timeout {},
        touch_port {{0, 0, 0, 0}, 0, 0, 1.0f, 1.0f, 0, 0},
        accumulated_vscroll_delta {},
        accumulated_hscroll_delta {} {
    }

    // Keep track of alt+ctrl+shift key combo
    int shortcutFlags;

    std::vector<gamepad_t> gamepads;
    std::unique_ptr<platf::client_input_t> client_context;

    safe::mail_raw_t::event_t<input::touch_port_t> touch_port_event;
    platf::feedback_queue_t feedback_queue;

    /// 排隊中的一則輸入。data 空的是內部標記：控制連線重連，到這裡為止按著的要放開（release_lost_inputs）。
    /// 網路來的至少有一個標頭那麼長（passthrough 擋掉更短的），不會和標記混淆
    struct queued_input_t {
      std::vector<uint8_t> data;
      std::chrono::steady_clock::time_point at;  ///< §INPUT-QUEUE-LAG 診斷：入佇列的時刻
      held_inputs::path_e via;  ///< 從哪條路來
    };

    std::list<queued_input_t> input_queue;
    std::mutex input_queue_lock;

    // §INPUT-RECONNECT-RELEASE（SV-R078）：這一場目前按著什麼（規則在 held_inputs.h）、正在處理的那一則從哪條路來。
    // 兩個都只在輸入執行緒存取
    held_inputs::tracker_t held;
    held_inputs::path_e current_via = held_inputs::path_e::control;

    thread_pool_util::ThreadPool::task_id_t mouse_left_button_timeout;

    input::touch_port_t touch_port;
    // §CLIENT-CURSOR：touch_port 現在也由 control 執行緒讀（host_point_to_stream_position 只要在那一刻的位移與比例）；
    // touch_port_mtx 只保護「換一份 touch_port」這件事，不保護欄位內容的邏輯（換算在鎖外用複本做）。
    mutable std::mutex touch_port_mtx;
    // §CLIENT-CURSOR：觀看端絕對座標的觀察者（場次開始時設定，輸入執行緒呼叫）；沒協商到就不設。
    std::function<void(int, int)> client_cursor_abs_observer;

    // §CLIENT-CURSOR（Linux／KMS 熱點量測）：取樣執行緒經 platf::linux_cursor_probe_* 查詢，只在輸入執行緒寫這兩個 atomic（查詢端只讀）：
    // mouse_down_mask 是 mouse_press 的同步複本（bit i = 第 i 顆按著），last_mouse_input_ms 只記非量測的滑鼠輸入
    // （量測自己送的絕對座標不經這裡，避免把自己判定成外部輸入而中斷量測）。
    std::atomic<std::uint32_t> mouse_down_mask {0};
    std::atomic<std::uint64_t> last_mouse_input_ms {0};

    int32_t accumulated_vscroll_delta;
    int32_t accumulated_hscroll_delta;

#ifdef _WIN32
    // §SC-HID: handle to the virtual Steam Controller HID device (may be null
    // if the UMDF2 driver is not installed or device enumeration failed)
    VIPLE_SCHID_HANDLE sc_hid_handle = nullptr;

    // Dedicated polling thread: forwards Steam feature events every 20 ms
    // independently of SC input packet flow, and triggers a one-shot device
    // reconnect 500 ms after session start so Steam re-runs GetControllerInfo
    // with the proxy already active.
    std::thread sc_hid_poll_thread;
    std::atomic<bool> sc_hid_thread_active{false};

    // §SC-HID-GATE（2026-11-18）：虛擬裝置平常是停用的（Steam 看不到）。這一場的 client 送來實體手把的 feature 回應或
    // input report（sc_client_evidence）之後，poll 執行緒才把裝置啟用（sc_dev_ready）；在那之前 input 路徑不開 handle
    // ——VipleSCHidOpen 找不到裝置會去跑安裝腳本。
    std::atomic<bool> sc_client_evidence{false};
    std::atomic<bool> sc_dev_ready{false};

    // §SC-KEEPALIVE 2026-07-02：Steam 的 CGetControllerInfoWorkItem 需要
    // input pipe 有資料——真實有線 SC 醒著時持續吐 0x45，read 乾涸時
    // Steam 每秒 Read failure、11 秒逾時就把控制器踢掉（disconnect/
    // reconnect 循環，使用者端表現為「偵測不到任何手把」）。實體控制器
    // 閒置入睡（不吐 0x45）或短暫沒人按時就會發生。poll thread 在
    // 「500ms 內無真實注入」時以 4Hz 重放快取的最後一筆真實 report
    // （沒有就用中性零值 0x45），session 結束即停止 → host 端自然斷開。
    std::atomic<int64_t> sc_last_real_inject_us{0};
    std::mutex sc_last_report_mutex;
    // byte0 = 首筆真實 report 的原 id（USB/BLE 直連 0x45、經 Puck 0x42），keepalive
    // 重放時原樣沿用；本 session 尚無真實資料時 byte0 仍為 0 → 重放中性零值 0x45。
    uint8_t sc_last_report[64] = {};

    // §SC-HID WP2（2026-09-02）：以下計數改為 per-session（原本是函式內 static，
    // process 級 → 第二場 session 起永遠看不到 "First report injected"、write
    // failed 的節流也跨 session 累積，log 上無法對帳）。
    bool sc_first_inject_logged = false;        // 只由 input 執行緒讀寫
    unsigned long sc_write_fail_count = 0;      // VipleSCHidWrite 回 0 的次數（input 執行緒）
    unsigned long sc_write_skip_count = 0;      // VipleSCHidWrite 回 2 的次數（input 執行緒）
    std::atomic<unsigned long> sc_keepalive_count{0};  // poll 執行緒寫、解構子讀

    // §SC-HID Round 1（審查修正）：per-session 統計差值。
    //   sc_poll_thread_started：poll 執行緒曾啟動 → final stats 一定印（不再被
    //     sc_hid_handle 是否開過閘住——控制器睡眠/純握手的 session 也要對帳）。
    //   sc_stats_baseline：啟動 poll 執行緒前一刻的 process 級快照，在啟動執行緒
    //     的那條執行緒上寫；std::thread 建構 synchronizes-with 執行緒起點、解構子
    //     又在 join 之後才讀，不需要額外同步。
    //   sc_last_drv_stats：poll 執行緒最近一次 GetFeature(0x05) 的結果（poll 執行
    //     緒寫、解構子 join 後讀；detach-self 的情況解構子本來就在 poll 執行緒上）。
    bool sc_poll_thread_started = false;
    VipleSCHidStats sc_stats_baseline {};
    VipleSCHidDrvStats sc_last_drv_stats {};
    bool sc_last_drv_stats_valid = false;
    unsigned long sc_last_drv_stats_err = 0;

    // 「本 session 差值 + process 累計」統計字串（10 s stats 與 final stats 共用）。
    // 判讀：okS − keepalive ≈ 本 session 真實注入數。
    std::string sc_hid_stats_line() const {
      VipleSCHidStats now {};
      VipleSCHidGetStats(&now);
      const auto &b = sc_stats_baseline;
      return "session okS=" + std::to_string(now.writeOk - b.writeOk)
           + " skippedS=" + std::to_string(now.writeSkipped - b.writeSkipped)
           + " failedS=" + std::to_string(now.writeFailed - b.writeFailed)
           + " featureEvtsS=" + std::to_string(now.notifyEvents - b.notifyEvents)
           + " responsesS=" + std::to_string(now.responsesDelivered - b.responsesDelivered)
           + " keepalive=" + std::to_string(sc_keepalive_count.load(std::memory_order_relaxed))
           + " | process " + VipleSCHidWriteDiag() + " " + VipleSCHidFeatureDiag();
    }

    ~input_t() {
      // Stop polling thread before closing the handle it may be using.
      sc_hid_thread_active.store(false, std::memory_order_relaxed);
      if (sc_hid_poll_thread.joinable()) {
        // §SC-TEARDOWN-FIX 2026-07-02：eager-poll（session alloc 即啟動
        // poll thread）之後，poll thread 每輪的 weak_ptr.lock() 可能成為
        // session 的最後一個 shared_ptr 持有者——此時本解構子會在 poll
        // thread 自己身上執行，join 自己會拋 std::system_error
        // （resource_deadlock_would_occur）→ 解構子內未捕捉 → terminate
        // → service 崩潰。實測指紋：v1.5.261/262 每場 session 結束後
        // sunshine.log 都重新開始（service 自動重啟）、session 期間的
        // [SC-HID] 記錄全數隨舊 log 消失。在自己執行緒上改 detach：
        // active 旗標已為 false，poll loop 下一輪 weak lock 失敗即自然
        // 退出；detach 後 thread 物件可安全解構。
        if (sc_hid_poll_thread.get_id() == std::this_thread::get_id()) {
          sc_hid_poll_thread.detach();
        }
        else {
          sc_hid_poll_thread.join();
        }
      }

      // §SC-HID Round 1（審查修正 major）：final stats 只看「poll 執行緒曾啟動」，
      // 不被 sc_hid_handle 擋——input 端的 lazy-open 只在收到 SC 封包時發生，控制
      // 器睡眠或只有握手流量的 session 以前印不出這行，與 client 端的
      // `[SC-HID] rx stats(final)` 對不了帳。drv 段用 poll 執行緒最後一次 0x05 快照。
      if (sc_poll_thread_started) {
        BOOST_LOG(info) << "[SC-HID] Session ended, final write stats: " << sc_hid_stats_line()
                        << " | " << sc_hid_drv_stats_str(sc_last_drv_stats, sc_last_drv_stats_valid, sc_last_drv_stats_err);
      }
      if (sc_hid_handle) {
        VipleSCHidClose(sc_hid_handle);
        sc_hid_handle = nullptr;
      }
      // §SC-HID-GATE：這一場啟用過虛擬裝置：沒有別的場次還在用就停用回去。
      // §REVIEW-1215 R003：release 與 SetEnabled(0) 由 sc_hid_gate_release 在同一把鎖內完成，
      // 不會和新場次的 acquire+SetEnabled(1) 交錯。
      int rc = 1;
      if (sc_dev_ready.load() && sc_hid_gate_release(rc)) {
        const unsigned long cr = rc == 0 ? GetLastError() : 0;
        BOOST_LOG(info) << "[SC-HID] session ended - virtual Steam Controller disabled again (result=" << rc << ")";
        if (rc == 0) {
          // §SC-HID-GATE（2026-11-18 晚，實體手把實測）：場次剛結束時停用會被拒絕（每一場都是 result=0），
          // 裝置就一直留著、Steam 的 11 秒迴圈又回來；同一台機器稍後手動停用是成功的。所以在背景每秒再試，
          // 最多 20 秒；期間有新的場次把裝置拿去用就放棄（那一場結束時會再停用）。
          BOOST_LOG(warning) << "[SC-HID] disabling the virtual Steam Controller was refused (CONFIGRET=" << cr << "); retrying in the background";
          std::thread([]() {
            for (int i = 1; i <= 20; i++) {
              std::this_thread::sleep_for(std::chrono::seconds(1));
              int r = 0;
              if (!sc_hid_gate_try_disable(r)) {
                return;
              }
              if (r != 0) {
                BOOST_LOG(info) << "[SC-HID] virtual Steam Controller disabled on retry " << i << " (result=" << r << ")";
                return;
              }
            }
            BOOST_LOG(warning) << "[SC-HID] could not disable the virtual Steam Controller after 20 s (CONFIGRET=" << GetLastError()
                               << "); it stays enabled until the next session ends or the service restarts";
          }).detach();
        }
      }
    }
#endif
  };

  // §CLIENT-CURSOR（Linux／KMS 熱點量測）：只在輸入執行緒呼叫，記一筆滑鼠輸入時間給取樣執行緒查。
  // 量測自己排進輸入執行緒的絕對座標（platf::linux_cursor_probe_send_abs）不走這裡，不算外部輸入。
  void note_mouse_input(std::shared_ptr<input_t> &input) {
    input->last_mouse_input_ms.store(cursor_visibility::clock_ms(), std::memory_order_relaxed);
  }

  // §CLIENT-CURSOR（Linux／KMS）：mouse_press 每次變化之後把複本同步到 atomic（查詢端在取樣執行緒，不可直接讀 mouse_press）。
  void sync_mouse_down_mask(input_t &input) {
    std::uint32_t mask = 0;
    for (std::size_t i = 1; i < mouse_press.size(); ++i) {
      if (mouse_press[i]) {
        mask |= (1u << i);
      }
    }
    input.mouse_down_mask.store(mask, std::memory_order_relaxed);
  }

  /**
   * @brief Apply shortcut based on VKEY
   * @param keyCode The VKEY code
   * @return 0 if no shortcut applied, > 0 if shortcut applied.
   */
  inline int apply_shortcut(short keyCode) {
    constexpr auto VK_F1 = 0x70;
    constexpr auto VK_F13 = 0x7C;

    BOOST_LOG(debug) << "Apply Shortcut: 0x"sv << util::hex((std::uint8_t) keyCode).to_string_view();

    if (keyCode >= VK_F1 && keyCode <= VK_F13) {
      mail::man->event<int>(mail::switch_display)->raise(keyCode - VK_F1);
      return 1;
    }

    switch (keyCode) {
      case 0x4E /* VKEY_N */:
        display_cursor = !display_cursor;
        return 1;
    }

    return 0;
  }

  void print(PNV_REL_MOUSE_MOVE_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin relative mouse move packet--"sv << std::endl
      << "deltaX ["sv << util::endian::big(packet->deltaX) << ']' << std::endl
      << "deltaY ["sv << util::endian::big(packet->deltaY) << ']' << std::endl
      << "--end relative mouse move packet--"sv;
  }

  void print(PNV_ABS_MOUSE_MOVE_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin absolute mouse move packet--"sv << std::endl
      << "x      ["sv << util::endian::big(packet->x) << ']' << std::endl
      << "y      ["sv << util::endian::big(packet->y) << ']' << std::endl
      << "width  ["sv << util::endian::big(packet->width) << ']' << std::endl
      << "height ["sv << util::endian::big(packet->height) << ']' << std::endl
      << "--end absolute mouse move packet--"sv;
  }

  void print(PNV_MOUSE_BUTTON_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin mouse button packet--"sv << std::endl
      << "action ["sv << util::hex(packet->header.magic).to_string_view() << ']' << std::endl
      << "button ["sv << util::hex(packet->button).to_string_view() << ']' << std::endl
      << "--end mouse button packet--"sv;
  }

  void print(PNV_SCROLL_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin mouse scroll packet--"sv << std::endl
      << "scrollAmt1 ["sv << util::endian::big(packet->scrollAmt1) << ']' << std::endl
      << "--end mouse scroll packet--"sv;
  }

  void print(PSS_HSCROLL_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin mouse hscroll packet--"sv << std::endl
      << "scrollAmount ["sv << util::endian::big(packet->scrollAmount) << ']' << std::endl
      << "--end mouse hscroll packet--"sv;
  }

  void print(PNV_KEYBOARD_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin keyboard packet--"sv << std::endl
      << "keyAction ["sv << util::hex(packet->header.magic).to_string_view() << ']' << std::endl
      << "keyCode ["sv << util::hex(packet->keyCode).to_string_view() << ']' << std::endl
      << "modifiers ["sv << util::hex(packet->modifiers).to_string_view() << ']' << std::endl
      << "flags ["sv << util::hex(packet->flags).to_string_view() << ']' << std::endl
      << "--end keyboard packet--"sv;
  }

  /// §REVIEW-1111：UTF-8 文字封包的文字長度。header.size 是 client 給的，小於 4 會繞成超大值、大於實際長度會讀過頭；
  /// client 一次最多送 UTF8_TEXT_EVENT_MAX_COUNT 個位元組，入佇列時封包已補滿到 k_min_input_packet，所以夾在這個範圍內就安全。
  static int unicode_text_len(PNV_UNICODE_PACKET packet) {
    const int64_t n = (int64_t) util::endian::big(packet->header.size) - (int64_t) sizeof(packet->header.magic);
    return (int) std::clamp<int64_t>(n, 0, UTF8_TEXT_EVENT_MAX_COUNT);
  }

  void print(PNV_UNICODE_PACKET packet) {
    std::string text(packet->text, unicode_text_len(packet));
    BOOST_LOG(debug)
      << "--begin unicode packet--"sv << std::endl
      << "text ["sv << text << ']' << std::endl
      << "--end unicode packet--"sv;
  }

  void print(PNV_MULTI_CONTROLLER_PACKET packet) {
    // Moonlight spams controller packet even when not necessary
    BOOST_LOG(verbose)
      << "--begin controller packet--"sv << std::endl
      << "controllerNumber ["sv << packet->controllerNumber << ']' << std::endl
      << "activeGamepadMask ["sv << util::hex(packet->activeGamepadMask).to_string_view() << ']' << std::endl
      << "buttonFlags ["sv << util::hex((uint32_t) packet->buttonFlags | (packet->buttonFlags2 << 16)).to_string_view() << ']' << std::endl
      << "leftTrigger ["sv << util::hex(packet->leftTrigger).to_string_view() << ']' << std::endl
      << "rightTrigger ["sv << util::hex(packet->rightTrigger).to_string_view() << ']' << std::endl
      << "leftStickX ["sv << packet->leftStickX << ']' << std::endl
      << "leftStickY ["sv << packet->leftStickY << ']' << std::endl
      << "rightStickX ["sv << packet->rightStickX << ']' << std::endl
      << "rightStickY ["sv << packet->rightStickY << ']' << std::endl
      << "--end controller packet--"sv;
  }

  /**
   * @brief Prints a touch packet.
   * @param packet The touch packet.
   */
  void print(PSS_TOUCH_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin touch packet--"sv << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "pointerId ["sv << util::hex(packet->pointerId).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressureOrDistance ["sv << from_netfloat(packet->pressureOrDistance) << ']' << std::endl
      << "contactAreaMajor ["sv << from_netfloat(packet->contactAreaMajor) << ']' << std::endl
      << "contactAreaMinor ["sv << from_netfloat(packet->contactAreaMinor) << ']' << std::endl
      << "rotation ["sv << (uint32_t) packet->rotation << ']' << std::endl
      << "--end touch packet--"sv;
  }

  /**
   * @brief Prints a pen packet.
   * @param packet The pen packet.
   */
  void print(PSS_PEN_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin pen packet--"sv << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "toolType ["sv << util::hex(packet->toolType).to_string_view() << ']' << std::endl
      << "penButtons ["sv << util::hex(packet->penButtons).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressureOrDistance ["sv << from_netfloat(packet->pressureOrDistance) << ']' << std::endl
      << "contactAreaMajor ["sv << from_netfloat(packet->contactAreaMajor) << ']' << std::endl
      << "contactAreaMinor ["sv << from_netfloat(packet->contactAreaMinor) << ']' << std::endl
      << "rotation ["sv << (uint32_t) packet->rotation << ']' << std::endl
      << "tilt ["sv << (uint32_t) packet->tilt << ']' << std::endl
      << "--end pen packet--"sv;
  }

  /**
   * @brief Prints a controller arrival packet.
   * @param packet The controller arrival packet.
   */
  void print(PSS_CONTROLLER_ARRIVAL_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin controller arrival packet--"sv << std::endl
      << "controllerNumber ["sv << (uint32_t) packet->controllerNumber << ']' << std::endl
      << "type ["sv << util::hex(packet->type).to_string_view() << ']' << std::endl
      << "capabilities ["sv << util::hex(packet->capabilities).to_string_view() << ']' << std::endl
      << "supportedButtonFlags ["sv << util::hex(packet->supportedButtonFlags).to_string_view() << ']' << std::endl
      << "--end controller arrival packet--"sv;
  }

  /**
   * @brief Prints a controller touch packet.
   * @param packet The controller touch packet.
   */
  void print(PSS_CONTROLLER_TOUCH_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin controller touch packet--"sv << std::endl
      << "controllerNumber ["sv << (uint32_t) packet->controllerNumber << ']' << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "pointerId ["sv << util::hex(packet->pointerId).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressure ["sv << from_netfloat(packet->pressure) << ']' << std::endl
      << "--end controller touch packet--"sv;
  }

  /**
   * @brief Prints a controller motion packet.
   * @param packet The controller motion packet.
   */
  void print(PSS_CONTROLLER_MOTION_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin controller motion packet--"sv << std::endl
      << "controllerNumber ["sv << util::hex(packet->controllerNumber).to_string_view() << ']' << std::endl
      << "motionType ["sv << util::hex(packet->motionType).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "z ["sv << from_netfloat(packet->z) << ']' << std::endl
      << "--end controller motion packet--"sv;
  }

  /**
   * @brief Prints a controller battery packet.
   * @param packet The controller battery packet.
   */
  void print(PSS_CONTROLLER_BATTERY_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin controller battery packet--"sv << std::endl
      << "controllerNumber ["sv << util::hex(packet->controllerNumber).to_string_view() << ']' << std::endl
      << "batteryState ["sv << util::hex(packet->batteryState).to_string_view() << ']' << std::endl
      << "batteryPercentage ["sv << util::hex(packet->batteryPercentage).to_string_view() << ']' << std::endl
      << "--end controller battery packet--"sv;
  }

  void print(void *payload) {
    auto header = (PNV_INPUT_HEADER) payload;

    switch (util::endian::little(header->magic)) {
      case MOUSE_MOVE_REL_MAGIC_GEN5:
        print((PNV_REL_MOUSE_MOVE_PACKET) payload);
        break;
      case MOUSE_MOVE_ABS_MAGIC:
        print((PNV_ABS_MOUSE_MOVE_PACKET) payload);
        break;
      case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
        print((PNV_MOUSE_BUTTON_PACKET) payload);
        break;
      case SCROLL_MAGIC_GEN5:
        print((PNV_SCROLL_PACKET) payload);
        break;
      case SS_HSCROLL_MAGIC:
        print((PSS_HSCROLL_PACKET) payload);
        break;
      case KEY_DOWN_EVENT_MAGIC:
      case KEY_UP_EVENT_MAGIC:
        print((PNV_KEYBOARD_PACKET) payload);
        break;
      case UTF8_TEXT_EVENT_MAGIC:
        print((PNV_UNICODE_PACKET) payload);
        break;
      case MULTI_CONTROLLER_MAGIC_GEN5:
        print((PNV_MULTI_CONTROLLER_PACKET) payload);
        break;
      case SS_TOUCH_MAGIC:
        print((PSS_TOUCH_PACKET) payload);
        break;
      case SS_PEN_MAGIC:
        print((PSS_PEN_PACKET) payload);
        break;
      case SS_CONTROLLER_ARRIVAL_MAGIC:
        print((PSS_CONTROLLER_ARRIVAL_PACKET) payload);
        break;
      case SS_CONTROLLER_TOUCH_MAGIC:
        print((PSS_CONTROLLER_TOUCH_PACKET) payload);
        break;
      case SS_CONTROLLER_MOTION_MAGIC:
        print((PSS_CONTROLLER_MOTION_PACKET) payload);
        break;
      case SS_CONTROLLER_BATTERY_MAGIC:
        print((PSS_CONTROLLER_BATTERY_PACKET) payload);
        break;
    }
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_REL_MOUSE_MOVE_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    note_mouse_input(input);  // §CLIENT-CURSOR（Linux／KMS 量測）：記最近滑鼠輸入
    input->mouse_left_button_timeout = DISABLE_LEFT_BUTTON_DELAY;
    platf::move_mouse(platf_input, util::endian::big(packet->deltaX), util::endian::big(packet->deltaY));
  }

  // §CLIENT-CURSOR：touch_port 的讀寫現在有兩個執行緒（輸入執行緒換算座標、control 執行緒反算位置），
  // 用一把鎖保護「換一份」：讀到的都是同一時間點的完整複本，換算在鎖外用複本做。
  static touch_port_t refreshed_touch_port(std::shared_ptr<input_t> &input) {
    std::lock_guard lk {input->touch_port_mtx};
    if (input->touch_port_event->peek()) {
      input->touch_port = *input->touch_port_event->pop();
    }
    return input->touch_port;
  }

  static touch_port_t copy_touch_port(std::shared_ptr<input_t> &input) {
    std::lock_guard lk {input->touch_port_mtx};
    return input->touch_port;
  }

  /**
   * @brief Converts client coordinates on the specified surface into screen coordinates.
   * @param input The input context.
   * @param val The cartesian coordinate pair to convert.
   * @param size The size of the client's surface containing the value.
   * @return The host-relative coordinate pair if a touchport is available.
   */
  std::optional<std::pair<float, float>> client_to_touchport(std::shared_ptr<input_t> &input, const std::pair<float, float> &val, const std::pair<float, float> &size) {
    const auto touch_port = refreshed_touch_port(input);  // §CLIENT-CURSOR：改用複本（member 由 touch_port_mtx 保護）
    if (!touch_port) {
      BOOST_LOG(verbose) << "Ignoring early absolute input without a touch port"sv;
      return std::nullopt;
    }

    auto scalarX = touch_port.width / size.first;
    auto scalarY = touch_port.height / size.second;

    float x = std::clamp(val.first, 0.0f, size.first) * scalarX;
    float y = std::clamp(val.second, 0.0f, size.second) * scalarY;

    auto offsetX = touch_port.client_offsetX;
    auto offsetY = touch_port.client_offsetY;

    x = std::clamp(x, offsetX, (size.first * scalarX) - offsetX);
    y = std::clamp(y, offsetY, (size.second * scalarY) - offsetY);

    /*
    x and y here below have the coordinates of the surface of the streaming resolution,
    and are dependent on how that comes configured from the client (scalar_inv is calculated
    from the proportion of that and the device's **physical** size).
    */
    x = (x - offsetX) * touch_port.scalar_inv;
    y = (y - offsetY) * touch_port.scalar_inv;

    /*
    This final operation is a bit weird and has been brought about with lots of trial and error. A better
    way to do this may exist.

    Basically, this is what makes the touchscreen map to the coordinates inputtino expects properly.
    Since inputtino's dimensions are now logical (because scaling breaks everything otherwise), using the previous
    x and y coordinates would be incorrect when screens are scaled, because the touch port is smaller (or larger)
    by a factor (that factor is touch_port.scalar_tpcoords), and that factor must be used to account for that difference
    when moving the cursor. Otherwise, it will move either slower or faster than your finger proportionally to
    scalar_tpcoords, and be offset *inversely* proportionally to scalar_tpcoords. So you must account for both differences
    by multiplying and dividing.
    */
    float final_x = (x + touch_port.offset_x * touch_port.scalar_tpcoords) / touch_port.scalar_tpcoords;
    float final_y = (y + touch_port.offset_y * touch_port.scalar_tpcoords) / touch_port.scalar_tpcoords;
    return std::pair {final_x, final_y};
  }

  // §CLIENT-CURSOR（Linux／KMS 熱點量測）：登記中的那一場（弱參照，場次結束就失效）。
  // platf::linux_cursor_probe_* 在取樣執行緒經它查狀態、把量測座標排進輸入執行緒；不持有強參照，
  // 場次不結束就不會讓 input_t 多活一場。
  static std::weak_ptr<input_t> linux_cursor_probe_input;

  void set_client_cursor_absolute_observer(std::shared_ptr<input_t> &input, std::function<void(int, int)> observer) {
    if (input) {
      input->client_cursor_abs_observer = std::move(observer);
      linux_cursor_probe_input = input;  // §CLIENT-CURSOR（Linux／KMS）：同場登記量測寄送與查詢的目標
    }
  }

  /**
   * @brief §CLIENT-CURSOR：client_to_touchport 的反算（主機螢幕像素 → 串流畫面內的比例 0..65535）。
   * @details 正算把觀看端表面座標乘 scalarX、扣掉 client_offset（黑邊）、乘 scalar_inv（進顯示器像素）、
   *          再用 scalar_tpcoords 與 offset_x 換到 host-relative；這裡逐項反過來（黑邊位移加回來），
   *          得到的是整張串流畫面（含黑邊）的比例，與正算互為反函式。touch_port 還沒到位回空的。
   */
  std::optional<std::pair<std::uint16_t, std::uint16_t>> host_point_to_stream_position(std::shared_ptr<input_t> &input, int host_x, int host_y) {
    if (!input) {
      return std::nullopt;
    }
    const auto touch_port = refreshed_touch_port(input);
    if (!touch_port || touch_port.width <= 0 || touch_port.height <= 0 ||
        touch_port.scalar_inv == 0.0f || touch_port.scalar_tpcoords == 0.0f) {
      return std::nullopt;
    }
    const auto invert = [&touch_port](float host, int offset, float client_offset, int width) -> std::uint16_t {
      const float display_px = (host - offset) * touch_port.scalar_tpcoords;
      const float surface_px = display_px / touch_port.scalar_inv + client_offset;
      const float value = surface_px * (65535.0f / static_cast<float>(width));
      return static_cast<std::uint16_t>(std::clamp<long long>(std::llround(value), 0, 65535));
    };
    return std::pair {
      invert(static_cast<float>(host_x), touch_port.offset_x, touch_port.client_offsetX, touch_port.width),
      invert(static_cast<float>(host_y), touch_port.offset_y, touch_port.client_offsetY, touch_port.height)};
  }

  /**
   * @brief Multiply a polar coordinate pair by a cartesian scaling factor.
   * @param r The radial coordinate.
   * @param angle The angular coordinate (radians).
   * @param scalar The scalar cartesian coordinate pair.
   * @return The scaled radial coordinate.
   */
  float multiply_polar_by_cartesian_scalar(float r, float angle, const std::pair<float, float> &scalar) {
    // Convert polar to cartesian coordinates
    float x = r * std::cos(angle);
    float y = r * std::sin(angle);

    // Scale the values
    x *= scalar.first;
    y *= scalar.second;

    // Convert the result back to a polar radial coordinate
    return std::sqrt(std::pow(x, 2) + std::pow(y, 2));
  }

  std::pair<float, float> scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar) {
    // If the rotation is unknown, we'll just scale both axes equally by using
    // a 45-degree angle for our scaling calculations
    float angle = rotation == LI_ROT_UNKNOWN ? (M_PI / 4) : (rotation * (M_PI / 180));

    // If we have a major but not a minor axis, treat the touch as circular
    float major = val.first;
    float minor = val.second != 0.0f ? val.second : val.first;

    // The minor axis is perpendicular to major axis so the angle must be rotated by 90 degrees
    return {multiply_polar_by_cartesian_scalar(major, angle, scalar), multiply_polar_by_cartesian_scalar(minor, angle + (M_PI / 2), scalar)};
  }

  /// §LAT-2D：累計位移滑鼠。只處理比上一筆新的（UNSEQUENCED 會亂序、client 每筆送兩份），位移＝這次累計−上次累計，
  /// 超過 short 範圍就拆成多次移動
  void passthrough(std::shared_ptr<input_t> &input, PSS_REL_MOUSE_CUM_PACKET packet) {
    const uint32_t seq = util::endian::little(packet->seq);
    const int32_t cx = (int32_t) util::endian::little((uint32_t) packet->cumX);
    const int32_t cy = (int32_t) util::endian::little((uint32_t) packet->cumY);
    int64_t dx, dy;
    if (!input->rel_cum_init) {
      input->rel_cum_init = true;
      dx = cx;  // client 每個 session 從 0 開始累計
      dy = cy;
    } else {
      if ((int32_t) (seq - input->rel_cum_seq) <= 0) {
        return;  // 舊的或重複的
      }
      dx = (int32_t) ((uint32_t) cx - (uint32_t) input->rel_cum_x);
      dy = (int32_t) ((uint32_t) cy - (uint32_t) input->rel_cum_y);
    }
    input->rel_cum_seq = seq;
    input->rel_cum_x = cx;
    input->rel_cum_y = cy;
    if (!config::input.mouse) {
      return;
    }
    note_mouse_input(input);  // §CLIENT-CURSOR（Linux／KMS 量測）：記最近滑鼠輸入
    // §REVIEW-1111：一筆封包的位移上限。累計值相減可以到 ±2^31，下面的迴圈一步最多 32767，
    // 一筆封包就能打出約六萬次 SendInput，把唯一的輸入執行緒佔住。真實的滑鼠一筆不會超過幾千；
    // 超過 ±65534（兩步）的部分直接捨棄——那不是滑鼠移動，是序號亂掉或刻意的值。
    dx = std::clamp<int64_t>(dx, -2 * (int64_t) INT16_MAX, 2 * (int64_t) INT16_MAX);
    dy = std::clamp<int64_t>(dy, -2 * (int64_t) INT16_MAX, 2 * (int64_t) INT16_MAX);
    while (dx != 0 || dy != 0) {
      const int stepX = (int) std::clamp<int64_t>(dx, INT16_MIN, INT16_MAX);
      const int stepY = (int) std::clamp<int64_t>(dy, INT16_MIN, INT16_MAX);
      input->mouse_left_button_timeout = DISABLE_LEFT_BUTTON_DELAY;
      platf::move_mouse(platf_input, stepX, stepY);
      dx -= stepX;
      dy -= stepY;
    }
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_ABS_MOUSE_MOVE_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }
    note_mouse_input(input);  // §CLIENT-CURSOR（Linux／KMS 量測）：記最近滑鼠輸入（量測自己的座標不走這條路）

    if (input->mouse_left_button_timeout == DISABLE_LEFT_BUTTON_DELAY) {
      input->mouse_left_button_timeout = ENABLE_LEFT_BUTTON_DELAY;
    }

    // §REVIEW-1215 R003：x/y（以及下面的 width/height）在 moonlight-common-c 是 16 位元整數（short），
    // 不是 netfloat；util::endian::big 只是位元組互換，不會產生 NaN／Inf，不需要 NaN 夾制。
    float x = util::endian::big(packet->x);
    float y = util::endian::big(packet->y);

    // Prevent divide by zero
    // Don't expect it to happen, but just in case
    if (!packet->width || !packet->height) {
      BOOST_LOG(warning) << "Moonlight passed invalid dimensions"sv;

      return;
    }

    auto width = (float) util::endian::big(packet->width);
    auto height = (float) util::endian::big(packet->height);
    // §REVIEW-1215 SV-R003：width／height 是有號 16 位元，上面只擋 0；負值會讓 client_to_touchport 裡
    // std::clamp 的上限小於下限（未定義行為，開了 libstdc++ assertions 的建置會 abort）。合法 client 送的是正的視窗尺寸。
    if (width <= 0.0f || height <= 0.0f) {
      BOOST_LOG(warning) << "Moonlight passed invalid dimensions"sv;

      return;
    }

    auto tpcoords = client_to_touchport(input, {x, y}, {width, height});
    if (!tpcoords) {
      return;
    }

    const auto touch_port = copy_touch_port(input);  // §CLIENT-CURSOR：不用 member 參照（member 由 touch_port_mtx 保護）

    int touch_port_dim_x;
    int touch_port_dim_y;
    if (touch_port.env_logical_width != 0 && touch_port.env_logical_height != 0) {
      touch_port_dim_x = touch_port.env_logical_width;
      touch_port_dim_y = touch_port.env_logical_height;
    } else {
      touch_port_dim_x = touch_port.env_width;
      touch_port_dim_y = touch_port.env_height;
    }

    platf::touch_port_t abs_port {
      touch_port.offset_x,
      touch_port.offset_y,
      touch_port_dim_x,
      touch_port_dim_y
    };

    // §CLIENT-CURSOR：登記這次絕對座標（主機像素）給游標狀態判斷（「被拉回去」偵測用）；沒協商到時 observer 是空的。
    if (input->client_cursor_abs_observer) {
      input->client_cursor_abs_observer(
        static_cast<int>(std::lround(tpcoords->first)),
        static_cast<int>(std::lround(tpcoords->second)));
    }
    platf::abs_mouse(platf_input, abs_port, tpcoords->first, tpcoords->second);
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_MOUSE_BUTTON_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    note_mouse_input(input);  // §CLIENT-CURSOR（Linux／KMS 量測）：記最近滑鼠輸入
    auto release = util::endian::little(packet->header.magic) == MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5;
    auto button = util::endian::big(packet->button);
    if (button > 0 && button < mouse_press.size()) {
      if (mouse_press[button] != release) {
        // button state is already what we want
        if (release) {
          input->held.button(button, false, input->current_via);
        } else {
          input->held.button_again(button, input->current_via);
        }
        return;
      }

      mouse_press[button] = !release;
      sync_mouse_down_mask(*input);  // §CLIENT-CURSOR（Linux／KMS 量測）
      input->held.button(button, !release, input->current_via);
    }
    /**
     * When Moonlight sends mouse input through absolute coordinates,
     * it's possible that BUTTON_RIGHT is pressed down immediately after releasing BUTTON_LEFT.
     * As a result, Sunshine will left-click on hyperlinks in the browser before right-clicking
     *
     * This can be solved by delaying BUTTON_LEFT, however, any delay on input is undesirable during gaming
     * As a compromise, Sunshine will only put delays on BUTTON_LEFT when
     * absolute mouse coordinates have been sent.
     *
     * Try to make sure BUTTON_RIGHT gets called before BUTTON_LEFT is released.
     *
     * input->mouse_left_button_timeout can only be nullptr
     * when the last mouse coordinates were absolute
     */
    if (button == BUTTON_LEFT && release && !input->mouse_left_button_timeout) {
      auto f = [=]() {
        auto left_released = mouse_press[BUTTON_LEFT];
        if (left_released) {
          // Already released left button
          // §REVIEW-1215 SV-R003：這條提早返回原本沒清掉欄位，留著已結束任務的 id：之後右鍵按下一律被當成
          // 「左鍵延遲中」只送一次點擊、左鍵延遲也不再啟用。只清任務 id，不動相對移動設的 DISABLE_LEFT_BUTTON_DELAY。
          if (input->mouse_left_button_timeout > DISABLE_LEFT_BUTTON_DELAY) {
            input->mouse_left_button_timeout = nullptr;
          }
          return;
        }
        platf::button_mouse(platf_input, BUTTON_LEFT, release);

        mouse_press[BUTTON_LEFT] = false;
        sync_mouse_down_mask(*input);  // §CLIENT-CURSOR（Linux／KMS 量測）
        input->mouse_left_button_timeout = nullptr;
      };

      input->mouse_left_button_timeout = task_pool.pushDelayed(std::move(f), 10ms).task_id;

      return;
    }
    if (
      button == BUTTON_RIGHT && !release &&
      input->mouse_left_button_timeout > DISABLE_LEFT_BUTTON_DELAY
    ) {
      platf::button_mouse(platf_input, BUTTON_RIGHT, false);
      platf::button_mouse(platf_input, BUTTON_RIGHT, true);

      mouse_press[BUTTON_RIGHT] = false;
      sync_mouse_down_mask(*input);  // §CLIENT-CURSOR（Linux／KMS 量測）
      input->held.button(BUTTON_RIGHT, false, input->current_via);

      return;
    }

    platf::button_mouse(platf_input, button, release);
  }

  short map_keycode(short keycode) {
    auto it = config::input.keybindings.find(keycode);
    if (it != std::end(config::input.keybindings)) {
      return it->second;
    }

    return keycode;
  }

  /**
   * @brief Update flags for keyboard shortcut combo's
   */
  inline void update_shortcutFlags(int *flags, short keyCode, bool release) {
    switch (keyCode) {
      case VKEY_SHIFT:
      case VKEY_LSHIFT:
      case VKEY_RSHIFT:
        if (release) {
          *flags &= ~input_t::SHIFT;
        } else {
          *flags |= input_t::SHIFT;
        }
        break;
      case VKEY_CONTROL:
      case VKEY_LCONTROL:
      case VKEY_RCONTROL:
        if (release) {
          *flags &= ~input_t::CTRL;
        } else {
          *flags |= input_t::CTRL;
        }
        break;
      case VKEY_MENU:
      case VKEY_LMENU:
      case VKEY_RMENU:
        if (release) {
          *flags &= ~input_t::ALT;
        } else {
          *flags |= input_t::ALT;
        }
        break;
    }
  }

  /**
   * @brief 照這一場還按著的鍵重算 Ctrl／Alt／Shift。
   * @details §REVIEW-1223 U1（上游 Sunshine 9f7daa5e）：左右兩顆同時按著時放開一顆，旗標不可以跟著清掉；而且要用 client 送來的
   * 鍵碼，不用換鍵之後的——這個旗標是拿來和封包裡的 modifiers 比的，把右 Alt 換成 Win 時用換過的鍵碼會一直補一個 Alt。
   */
  void refresh_shortcut_flags(input_t &input) {
    input.shortcutFlags = 0;
    input.held.for_each_key([&](key_press_id_t kpid) {
      update_shortcutFlags(&input.shortcutFlags, vk_from_kpid(kpid) & 0x00FF, false);
    });
  }

  bool is_modifier(uint16_t keyCode) {
    switch (keyCode) {
      case VKEY_SHIFT:
      case VKEY_LSHIFT:
      case VKEY_RSHIFT:
      case VKEY_CONTROL:
      case VKEY_LCONTROL:
      case VKEY_RCONTROL:
      case VKEY_MENU:
      case VKEY_LMENU:
      case VKEY_RMENU:
        return true;
      default:
        return false;
    }
  }

  void send_key_and_modifiers(uint16_t key_code, bool release, uint8_t flags, uint8_t synthetic_modifiers) {
    if (!release) {
      // Press any synthetic modifiers required for this key
      if (synthetic_modifiers & MODIFIER_SHIFT) {
        platf::keyboard_update(platf_input, VKEY_SHIFT, false, flags);
      }
      if (synthetic_modifiers & MODIFIER_CTRL) {
        platf::keyboard_update(platf_input, VKEY_CONTROL, false, flags);
      }
      if (synthetic_modifiers & MODIFIER_ALT) {
        platf::keyboard_update(platf_input, VKEY_MENU, false, flags);
      }
    }

    platf::keyboard_update(platf_input, map_keycode(key_code), release, flags);

    if (!release) {
      // Raise any synthetic modifier keys we pressed
      if (synthetic_modifiers & MODIFIER_SHIFT) {
        platf::keyboard_update(platf_input, VKEY_SHIFT, true, flags);
      }
      if (synthetic_modifiers & MODIFIER_CTRL) {
        platf::keyboard_update(platf_input, VKEY_CONTROL, true, flags);
      }
      if (synthetic_modifiers & MODIFIER_ALT) {
        platf::keyboard_update(platf_input, VKEY_MENU, true, flags);
      }
    }
  }

  void repeat_key(uint16_t key_code, uint8_t flags, uint8_t synthetic_modifiers) {
    // If key no longer pressed, stop repeating
    if (!key_press[make_kpid(key_code, flags)]) {
      key_press_repeat_id = nullptr;
      return;
    }

    send_key_and_modifiers(key_code, false, flags, synthetic_modifiers);

    key_press_repeat_id = task_pool.pushDelayed(repeat_key, config::input.key_repeat_period, key_code, flags, synthetic_modifiers).task_id;
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_KEYBOARD_PACKET packet) {
    if (!config::input.keyboard) {
      return;
    }

    auto release = util::endian::little(packet->header.magic) == KEY_UP_EVENT_MAGIC;
    auto keyCode = packet->keyCode & 0x00FF;

    // Set synthetic modifier flags if the keyboard packet is requesting modifier
    // keys that are not current pressed.
    uint8_t synthetic_modifiers = 0;
    if (!release && !is_modifier(keyCode)) {
      if (!(input->shortcutFlags & input_t::SHIFT) && (packet->modifiers & MODIFIER_SHIFT)) {
        synthetic_modifiers |= MODIFIER_SHIFT;
      }
      if (!(input->shortcutFlags & input_t::CTRL) && (packet->modifiers & MODIFIER_CTRL)) {
        synthetic_modifiers |= MODIFIER_CTRL;
      }
      if (!(input->shortcutFlags & input_t::ALT) && (packet->modifiers & MODIFIER_ALT)) {
        synthetic_modifiers |= MODIFIER_ALT;
      }
    }

    const auto kpid = make_kpid(keyCode, packet->flags);
    auto &pressed = key_press[kpid];
    if (!pressed) {
      if (!release) {
        // A new key has been pressed down, we need to check for key combo's
        // If a key-combo has been pressed down, don't pass it through
        if (input->shortcutFlags == input_t::SHORTCUT && apply_shortcut(keyCode) > 0) {
          return;
        }

        if (key_press_repeat_id) {
          task_pool.cancel(key_press_repeat_id);
        }

        if (config::input.key_repeat_delay.count() > 0) {
          key_press_repeat_id = task_pool.pushDelayed(repeat_key, config::input.key_repeat_delay, keyCode, packet->flags, synthetic_modifiers).task_id;
        }
      } else {
        // Already released
        input->held.key(kpid, false, input->current_via);
        return;
      }
    } else if (!release) {
      // Already pressed down key
      input->held.key_again(kpid, input->current_via);
      return;
    }

    pressed = !release;
    input->held.key(kpid, !release, input->current_via);

    // [VIPLE-DIAG] Log key events for modifier/IME debugging
    if (is_modifier(keyCode)) {
      auto mapped = map_keycode(keyCode);
#ifdef _WIN32
      // §LOG-TRIM：Windows 緊接著還有 keyboard_update 那一行，內容重複。只在這一層改了什麼（換鍵、補修飾鍵、組合鍵）時才印
      const bool worth_logging = mapped != keyCode || synthetic_modifiers != 0 || input->shortcutFlags != 0;
#else
      constexpr bool worth_logging = true;
#endif
      if (worth_logging) {
        BOOST_LOG(info) << "[VIPLE-DIAG] passthrough: keyCode=0x" << std::hex << keyCode
                        << " mapped=0x" << mapped << std::dec
                        << " release=" << release
                        << " flags=0x" << (int) packet->flags
                        << " modifiers=0x" << (int) packet->modifiers
                        << " synthetic=0x" << (int) synthetic_modifiers
                        << " shortcutFlags=" << input->shortcutFlags;
      }
    }

    send_key_and_modifiers(keyCode, release, packet->flags, synthetic_modifiers);

    if (is_modifier(keyCode)) {
      refresh_shortcut_flags(*input);
    }
  }

  /**
   * @brief Called to pass a vertical scroll message the platform backend.
   * @param input The input context pointer.
   * @param packet The scroll packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PNV_SCROLL_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }
    note_mouse_input(input);  // §CLIENT-CURSOR（Linux／KMS 量測）：記最近滑鼠輸入

    if (config::input.high_resolution_scrolling) {
      platf::scroll(platf_input, util::endian::big(packet->scrollAmt1));
    } else {
      input->accumulated_vscroll_delta += util::endian::big(packet->scrollAmt1);
      auto full_ticks = input->accumulated_vscroll_delta / WHEEL_DELTA;
      if (full_ticks) {
        // Send any full ticks that have accumulated and store the rest
        platf::scroll(platf_input, full_ticks * WHEEL_DELTA);
        input->accumulated_vscroll_delta -= full_ticks * WHEEL_DELTA;
      }
    }
  }

  /**
   * @brief Called to pass a horizontal scroll message the platform backend.
   * @param input The input context pointer.
   * @param packet The scroll packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_HSCROLL_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }
    note_mouse_input(input);  // §CLIENT-CURSOR（Linux／KMS 量測）：記最近滑鼠輸入

    if (config::input.high_resolution_scrolling) {
      platf::hscroll(platf_input, util::endian::big(packet->scrollAmount));
    } else {
      input->accumulated_hscroll_delta += util::endian::big(packet->scrollAmount);
      auto full_ticks = input->accumulated_hscroll_delta / WHEEL_DELTA;
      if (full_ticks) {
        // Send any full ticks that have accumulated and store the rest
        platf::hscroll(platf_input, full_ticks * WHEEL_DELTA);
        input->accumulated_hscroll_delta -= full_ticks * WHEEL_DELTA;
      }
    }
  }

  void passthrough(PNV_UNICODE_PACKET packet) {
    if (!config::input.keyboard) {
      return;
    }

    platf::unicode(platf_input, packet->text, unicode_text_len(packet));
  }

  /**
   * @brief Called to pass a controller arrival message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller arrival packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_ARRIVAL_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    if (input->gamepads[packet->controllerNumber].id >= 0) {
      BOOST_LOG(warning) << "ControllerNumber already allocated ["sv << packet->controllerNumber << ']';
      return;
    }

    platf::gamepad_arrival_t arrival {
      packet->type,
      util::endian::little(packet->capabilities),
      util::endian::little(packet->supportedButtonFlags),
    };

    auto id = alloc_id(gamepadMask);
    if (id < 0) {
      return;
    }

    // Allocate a new gamepad
    if (platf::alloc_gamepad(platf_input, {id, packet->controllerNumber}, arrival, input->feedback_queue)) {
      free_id(gamepadMask, id);
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    // §REVIEW-1215 R003：重新配置同一個 controllerNumber 前，先取消舊的 BACK→HOME
    // 延遲任務並清掉按鍵狀態，避免舊任務對新手把送 HOME 或強制放開 BACK。
    if (gamepad.back_timeout_id) {
      task_pool.cancel(gamepad.back_timeout_id);
      gamepad.back_timeout_id = nullptr;
    }
    gamepad.id = id;
    gamepad.arrival = arrival;
    gamepad.seen_input = false;
    gamepad.parked = false;
    gamepad.back_button_state = button_state_e::NONE;
    gamepad.home_held = false;
    gamepad.gamepad_state = {};
    input->held.pad_gone(packet->controllerNumber);
  }

  /**
   * @brief Normalizes coordinates to monitor-local logical touch dimensions.
   * @param touch_port The current touch port metadata.
   * @param coords The in/out coordinate pair to normalize.
   * @return The monitor-local touch port, or std::nullopt if dimensions are invalid.
   */
  std::optional<platf::touch_port_t> monitor_touch_port(const input::touch_port_t &touch_port, std::pair<float, float> &coords) {
    const float monitor_logical_w = (touch_port.width * touch_port.scalar_inv) / touch_port.scalar_tpcoords;
    const float monitor_logical_h = (touch_port.height * touch_port.scalar_inv) / touch_port.scalar_tpcoords;
    if (monitor_logical_w <= 0.0f || monitor_logical_h <= 0.0f) {
      BOOST_LOG(warning) << "Ignoring touch/pen input due to invalid logical touch dimensions"sv;
      return std::nullopt;
    }

    coords.first = (coords.first - touch_port.offset_x) / monitor_logical_w;
    coords.second = (coords.second - touch_port.offset_y) / monitor_logical_h;

    return platf::touch_port_t {
      touch_port.offset_x,
      touch_port.offset_y,
      static_cast<int>(monitor_logical_w),
      static_cast<int>(monitor_logical_h)
    };
  }

  /**
   * @brief Called to pass a touch message to the platform backend.
   * @param input The input context pointer.
   * @param packet The touch packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_TOUCH_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    // Convert the client normalized coordinates to touchport coordinates
    auto coords = client_to_touchport(input, {from_clamped_netfloat(packet->x, 0.0f, 1.0f) * 65535.f, from_clamped_netfloat(packet->y, 0.0f, 1.0f) * 65535.f}, {65535.f, 65535.f});
    if (!coords) {
      return;
    }

    const auto touch_port = copy_touch_port(input);  // §CLIENT-CURSOR：不用 member 參照（member 由 touch_port_mtx 保護）

    auto abs_port = monitor_touch_port(touch_port, *coords);
    if (!abs_port) {
      return;
    }

    // Normalize rotation value to 0-359 degree range
    auto rotation = util::endian::little(packet->rotation);
    if (rotation != LI_ROT_UNKNOWN) {
      rotation %= 360;
    }

    // Normalize the contact area based on the touchport
    auto contact_area = scale_client_contact_area(
      {from_clamped_netfloat(packet->contactAreaMajor, 0.0f, 1.0f) * 65535.f,
       from_clamped_netfloat(packet->contactAreaMinor, 0.0f, 1.0f) * 65535.f},
      rotation,
      {abs_port->width / 65535.f, abs_port->height / 65535.f}
    );

    platf::touch_input_t touch {
      packet->eventType,
      rotation,
      util::endian::little(packet->pointerId),
      coords->first,
      coords->second,
      from_clamped_netfloat(packet->pressureOrDistance, 0.0f, 1.0f),
      contact_area.first,
      contact_area.second,
    };

    platf::touch_update(input->client_context.get(), *abs_port, touch);
    input->held.contact(input->current_via);
  }

  /**
   * @brief Called to pass a pen message to the platform backend.
   * @param input The input context pointer.
   * @param packet The pen packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_PEN_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    // Convert the client normalized coordinates to touchport coordinates
    auto coords = client_to_touchport(input, {from_clamped_netfloat(packet->x, 0.0f, 1.0f) * 65535.f, from_clamped_netfloat(packet->y, 0.0f, 1.0f) * 65535.f}, {65535.f, 65535.f});
    if (!coords) {
      return;
    }

    const auto touch_port = copy_touch_port(input);  // §CLIENT-CURSOR：不用 member 參照（member 由 touch_port_mtx 保護）

    auto abs_port = monitor_touch_port(touch_port, *coords);
    if (!abs_port) {
      return;
    }

    // Normalize rotation value to 0-359 degree range
    auto rotation = util::endian::little(packet->rotation);
    if (rotation != LI_ROT_UNKNOWN) {
      rotation %= 360;
    }

    // Normalize the contact area based on the touchport
    auto contact_area = scale_client_contact_area(
      {from_clamped_netfloat(packet->contactAreaMajor, 0.0f, 1.0f) * 65535.f,
       from_clamped_netfloat(packet->contactAreaMinor, 0.0f, 1.0f) * 65535.f},
      rotation,
      {abs_port->width / 65535.f, abs_port->height / 65535.f}
    );

    platf::pen_input_t pen {
      packet->eventType,
      packet->toolType,
      packet->penButtons,
      packet->tilt,
      rotation,
      coords->first,
      coords->second,
      from_clamped_netfloat(packet->pressureOrDistance, 0.0f, 1.0f),
      contact_area.first,
      contact_area.second,
    };

    platf::pen_update(input->client_context.get(), *abs_port, pen);
    input->held.contact(input->current_via);
  }

  /**
   * @brief Called to pass a controller touch message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller touch packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_TOUCH_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    platf::gamepad_touch_t touch {
      {gamepad.id, packet->controllerNumber},
      packet->eventType,
      util::endian::little(packet->pointerId),
      from_clamped_netfloat(packet->x, 0.0f, 1.0f),
      from_clamped_netfloat(packet->y, 0.0f, 1.0f),
      from_clamped_netfloat(packet->pressure, 0.0f, 1.0f),
    };

    platf::gamepad_touch(platf_input, touch);
    input->held.pad_touch(packet->controllerNumber, input->current_via);
  }

  /**
   * @brief Called to pass a controller motion message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller motion packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_MOTION_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    // §REVIEW-1215 R003：同類防護——client 送來的 netfloat 可能含 NaN／Inf，先過濾再交給平台層。
    const float mx = from_netfloat(packet->x);
    const float my = from_netfloat(packet->y);
    const float mz = from_netfloat(packet->z);
    if (!std::isfinite(mx) || !std::isfinite(my) || !std::isfinite(mz)) {
      return;
    }

    platf::gamepad_motion_t motion {
      {gamepad.id, packet->controllerNumber},
      packet->motionType,
      mx,
      my,
      mz,
    };

    platf::gamepad_motion(platf_input, motion);
  }

  /**
   * @brief Called to pass a controller battery message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller battery packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_BATTERY_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    platf::gamepad_battery_t battery {
      {gamepad.id, packet->controllerNumber},
      packet->batteryState,
      packet->batteryPercentage
    };

    platf::gamepad_battery(platf_input, battery);
  }

#ifdef _WIN32
  // §SC-HID: forward raw Steam Controller input report to the virtual HID device
  // §SC-HID Phase 2C：在 input 流量上 piggyback 輪詢 driver 的待辦 Steam feature
  // 事件（Steam 對虛擬裝置做 SET/GET_FEATURE 時 driver 會 push）。有事件就經 0x5505
  // 控制訊息把「Steam 實際的 query」轉給 client → 實體 SC。Steam 的 feature 動作不頻繁，
  // 用 ~100Hz 的 input rate 輪詢延遲足夠低，且省掉一條背景執行緒。
  // §REVIEW-1118B：input report 路徑不再呼叫。poll 執行緒每 20 ms 已經輪詢；feature 回應交付後仍會再呼叫一次。
  void poll_sc_hid_notify(std::shared_ptr<input_t> &input) {
    if (!input->sc_hid_handle) return;
    uint8_t op = 0, reportId = 0, seq = 0, query[64] = {};
    int qlen = 0;
    // 一次最多取幾筆，避免單次呼叫卡住（ring 通常只有 0~1 筆）。
    for (int i = 0; i < 4; i++) {
      // 0 = 無事件、-1 = GetFeature 失敗；input 端不做 reopen（poll 執行緒負責
      // 連續失敗偵測與退避），兩者都只是停止本輪。
      if (VipleSCHidPollNotify(input->sc_hid_handle, &op, &reportId, &seq, query, &qlen) <= 0) {
        break;
      }
      input->feedback_queue->raise(
          platf::gamepad_feedback_msg_t::make_sc_hid_feature_request(reportId, op, seq, query, (uint8_t)qlen));
      BOOST_LOG(info) << "[SC-HID] Steam feature op → client: op=" << (unsigned)op
                      << " reportId=0x" << util::hex(reportId).to_string_view()
                      << " seq=" << (unsigned)seq << " qlen=" << qlen;
    }
  }

  // §SC-HID 專用輪詢執行緒：每 20 ms 用獨立 handle 輪詢 driver feature 事件，
  // 不依賴 input 封包流量（解決 Steam 在第一個 input 封包到達前就查 GetControllerInfo 的時序問題）。
  // 啟動 500 ms 後觸發一次 device reconnect，讓 Steam 在 proxy 就緒後重跑握手。
  static void sc_hid_poll_loop(std::weak_ptr<input_t> weak_inp) {
    // §SC-REOPEN-BACKOFF-FIX (review batch 2)：reopen 退避。
    // VipleSCHidOpenDirect 刻意繞過 VipleSCHidOpen 的 5s 節流（poll
    // thread 自管 handle 生命週期），但裝置長期缺席時每輪（20ms）重開
    // = 每秒 ~50 次 SetupDiGetClassDevs 全列舉 + CreateFile 探測。
    // 策略：前 25 次失敗（~500ms）維持每輪快速重試（涵蓋 ForceReconnect
    // 後 PnP 重新列舉、與裝置剛消失的窗口），之後每 50 輪（~1s）一次，
    // 連續 >75 次再放慢到每 250 輪（~5s）。裝置一開成功即全部歸零。
    int reopen_fail_streak = 0;
    int reopen_cooldown = 0;   // 還要跳過幾輪才再嘗試 reopen

    // §SC-HID-INSTALL：沒裝驅動時是否自動安裝，照 sc_hid_auto_install（預設不自動安裝）
    VipleSCHidSetAutoInstall(config::input.sc_hid_auto_install ? 1 : 0);
    // 驅動沒裝（VipleSCHidSetEnabled 回 -1）或啟用被拒絕（回 0）時多久再試一次；
    // 這段期間裝置不算啟用，input 路徑不開 handle
    std::chrono::steady_clock::time_point enable_retry_at {};
    bool driver_missing_logged = false;
    bool enable_refused_logged = false;  // 啟用被拒絕只記第一次，之後每 5 秒的重試不再寫 log

    // §SC-HID-GATE：裝置平常停用著，這裡不開；等 client 的實體手把有回應（迴圈開頭）才啟用、開 handle
    VIPLE_SCHID_HANDLE poll_h = nullptr;

    // §SC-HID-GATE：以前場次開始 500 ms 無條件重連一次（讓 Steam 重跑握手）。client 沒有實體手把時那只會讓 Steam
    // 白等 11 秒；現在改由迴圈開頭的 GATE 在「有實體手把」時啟用裝置（等同重連），這個旗標只是讓下面的舊段落不再執行
    bool reconnect_done = true;
    int iter = 0;

    // §SC-HID Round 1（審查修正 major）：GET_FEATURE(0x03) 連續失敗計數。handle
    // 死掉（裝置被拔/重裝、PDO 重建）時 HidD_GetFeature 每輪都失敗，但舊碼失敗
    // 與無事件同回 0、永遠不會 close/reopen。連續 ≥50 次（20 ms × 50 ≈ 1 s）就
    // 關掉 handle 交給既有的 reopen 退避。
    int notify_fail_streak = 0;
    constexpr int kNotifyFailCloseAt = 50;

    // 逐筆 op 行的配額（只在本執行緒讀寫）。client 沒有實體 SC 時 Steam 等不到回應，對虛擬裝置的 SET_FEATURE 每秒
    // 重送 5～24 筆、整場不停，逐筆印佔 VR 中 host log 的三到八成。每次 reconnect 之後前 kFeatureLogBudget 筆照印
    // （Steam 重跑的握手都在這裡，G4 對帳用），之後只每 1000 筆印一行累計——筆數本來就在 10 秒的 write stats
    // （featureEvtsS）。client 有實體 SC（有回應交付、或最近有真實 report 注入）時握手是真的，補滿配額照印。
    constexpr int kFeatureLogBudget = 32;
    int feature_log_left = kFeatureLogBudget;
    unsigned long feature_log_muted = 0;
    unsigned long feature_responses_seen = 0;
    {
      VipleSCHidStats st {};
      VipleSCHidGetStats(&st);
      feature_responses_seen = st.responsesDelivered;  // process 累計：只看之後有沒有再動
    }

    // §SC-HID WP2.3：每 10 s 有變才印一行 write stats——本 session 差值
    // （okS/skippedS/failedS/featureEvtsS/responsesS + keepalive）+ process 累計
    // + driver Feature 0x05 統計。判讀：okS − keepalive ≈ 本 session 真實注入數；
    // drvSet>0 = Steam 的 SET_FEATURE(0x01) 真的進了 driver。
    auto next_stats_at = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::string last_stats_line;

    while (true) {
      auto inp = weak_inp.lock();
      if (!inp || !inp->sc_hid_thread_active.load(std::memory_order_relaxed)) break;

      // §SC-HID-GATE：這一場的 client 還沒有實體手把的任何回應：裝置維持停用，什麼都不做
      if (!inp->sc_dev_ready.load(std::memory_order_relaxed)) {
        if (!inp->sc_client_evidence.load(std::memory_order_relaxed)) {
          inp.reset();
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
          continue;
        }
        if (enable_retry_at != std::chrono::steady_clock::time_point {} &&
            std::chrono::steady_clock::now() < enable_retry_at) {
          inp.reset();
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
          continue;
        }
        int rc = sc_hid_gate_acquire_enable();
        if (rc != 1 && rc != 2) {
          // §REVIEW-1215 R003：SetEnabled(1) 回 0 代表 CM_* 失敗（不是成功），不能設成 ready；
          // 名額已在 sc_hid_gate_acquire_enable 內確認未占用，這裡不保留名額，5 秒後重試。
          if (rc == -1) {
            // §SC-HID-INSTALL：沒裝驅動。不把裝置當成已啟用（ready 會讓 input 路徑去開 handle）；設定允許時才要求安裝，
            // 之後每 5 秒再檢查一次（安裝完成就照常啟用）
            if (config::input.sc_hid_auto_install) {
              if (auto h = VipleSCHidOpen()) {
                VipleSCHidClose(h);  // 剛好裝好了：下一輪 SetEnabled 會成功
              }
            }
            if (!driver_missing_logged) {
              driver_missing_logged = true;
              BOOST_LOG(warning) << "[SC-HID] client has a Steam Controller, but the passthrough driver is not installed on this PC"
                                 << (config::input.sc_hid_auto_install ?
                                       " - installing it (sc_hid_auto_install = enabled): "sv :
                                       " - install it with the server installer, or set sc_hid_auto_install = enabled: "sv)
                                 << VipleSCHidLastDiag();
            }
          } else if (!enable_refused_logged) {
            enable_refused_logged = true;
            BOOST_LOG(warning) << "[SC-HID] enabling the virtual Steam Controller was refused (result=" << rc
                               << ", CONFIGRET=" << GetLastError() << "); retrying every 5 s";
          }
          enable_retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(5);
          inp.reset();
          continue;
        }
        if (rc == 2) {
          // 裝置本來就啟用著（另一場啟用的、或 service 啟動時沒停用成功）：照舊重連一次，讓 Steam 重跑握手
          rc = VipleSCHidForceReconnect() ? 3 : 2;
        }
        BOOST_LOG(info) << "[SC-HID] client has a Steam Controller - virtual device enabled (result=" << rc
                        << "; 1=enabled 3=was enabled, reconnected 2=was enabled, reconnect failed 0=failed -1=driver not installed)";
        inp->sc_dev_ready.store(true);
        reconnect_done = true;
        feature_log_left = kFeatureLogBudget;
        feature_log_muted = 0;
        reopen_fail_streak = 0;
        reopen_cooldown = 0;
        poll_h = VipleSCHidOpenDirect();
        if (poll_h) {
          BOOST_LOG(info) << "[SC-HID] Polling thread started, handle open";
        }
        else {
          // 字串刻意不含 "Polling thread started"：log 對帳時才分得出「開了」與「沒開」。算失敗 streak 的第一次，迴圈內不重印
          reopen_fail_streak = 1;
          BOOST_LOG(warning) << "[SC-HID] Polling thread: device NOT open (retry with backoff): " << VipleSCHidLastDiag();
        }
      }

      // Reopen if handle was closed by reconnect or device removal.
      if (!poll_h) {
        if (reopen_cooldown > 0) {
          --reopen_cooldown;
        }
        else {
          poll_h = VipleSCHidOpenDirect();
          if (poll_h) {
            reopen_fail_streak = 0;
            BOOST_LOG(info) << "[SC-HID] Polling thread handle reopened: " << VipleSCHidLastDiag();
          }
          else {
            ++reopen_fail_streak;
            if (reopen_fail_streak == 1) {
              // §SC-HID WP2.3：新 streak 的首次失敗才印（之後退避靜默）。
              BOOST_LOG(warning) << "[SC-HID] Polling thread handle reopen failed (will retry with backoff): "
                                 << VipleSCHidLastDiag();
            }
            if (reopen_fail_streak > 75) reopen_cooldown = 250;       // ~5s
            else if (reopen_fail_streak > 25) reopen_cooldown = 50;   // ~1s
            // else：不退避，下一輪（20ms）再試——剛消失/剛 reconnect 要快
          }
        }
      }

      // Forward any pending Steam feature events.
      if (poll_h) {
        uint8_t op = 0, reportId = 0, seq = 0, query[64] = {};
        int qlen = 0;
        for (int i = 0; i < 4; i++) {
          int r = VipleSCHidPollNotify(poll_h, &op, &reportId, &seq, query, &qlen);
          if (r < 0) {
            ++notify_fail_streak;  // 每輪最多 +1（第一次失敗就跳出）
            break;
          }
          notify_fail_streak = 0;  // 輪詢成功（有無事件皆算）就歸零
          if (r == 0) break;
          inp->feedback_queue->raise(
              platf::gamepad_feedback_msg_t::make_sc_hid_feature_request(reportId, op, seq, query, (uint8_t)qlen));
          {
            VipleSCHidStats st {};
            VipleSCHidGetStats(&st);
            const int64_t last_real_us = inp->sc_last_real_inject_us.load(std::memory_order_relaxed);
            const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (st.responsesDelivered != feature_responses_seen || (last_real_us != 0 && now_us - last_real_us < 5000000)) {
              feature_responses_seen = st.responsesDelivered;
              feature_log_left = kFeatureLogBudget;
            }
          }
          if (feature_log_left > 0) {
            BOOST_LOG(info) << "[SC-HID] Poll-thread: Steam feature → client: op=" << (unsigned)op
                            << " reportId=0x" << util::hex(reportId).to_string_view()
                            << " seq=" << (unsigned)seq;
            if (--feature_log_left == 0) {
              BOOST_LOG(info) << "[SC-HID] Poll-thread: per-op lines muted after " << kFeatureLogBudget
                              << " ops with no feature response or input report from the client"
                                 " (totals stay in write stats: featureEvtsS)";
            }
          }
          else if (++feature_log_muted % 1000 == 0) {
            // 字樣刻意不含「Steam feature → client」：那是和 Feature response delivered 逐筆配對用的 grep 樣式
            BOOST_LOG(info) << "[SC-HID] Poll-thread: " << feature_log_muted
                            << " Steam feature ops forwarded with per-op lines muted since the last reconnect (last op="
                            << (unsigned)op << " reportId=0x" << util::hex(reportId).to_string_view()
                            << " seq=" << (unsigned)seq << ")";
          }
        }
        if (notify_fail_streak >= kNotifyFailCloseAt) {
          BOOST_LOG(warning) << "[SC-HID] Poll-thread: GET_FEATURE(0x03) failed " << notify_fail_streak
                             << " times in a row (~1 s), closing handle for reopen: " << VipleSCHidFeatureDiag();
          VipleSCHidClose(poll_h);
          poll_h = nullptr;
          notify_fail_streak = 0;
          reopen_fail_streak = 0;  // 交給既有 reopen 退避（從快速重試窗口起算）
          reopen_cooldown = 0;
        }
      }

      // §SC-KEEPALIVE：500ms 內無真實注入 → 以 4Hz 重放最後一筆真實
      // report（或中性零值），維持 Steam 的 read pipe 活性。見 input_t
      // 內欄位註解。
      if (poll_h) {
        static thread_local int64_t lastKeepaliveUs = 0;
        static thread_local bool keepaliveLogged = false;
        int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        int64_t lastReal = inp->sc_last_real_inject_us.load(std::memory_order_relaxed);
        // §REVIEW-1118B：還沒到該重放的時候不拿鎖。手把有在送 report 時，這是每 20 ms 的快速路徑。
        if ((nowUs - lastReal) > 500000 && (nowUs - lastKeepaliveUs) >= 250000) {
          uint8_t buf[64];
          int wr = 0;
          bool wrote = false;
          {
            std::lock_guard<std::mutex> lk(inp->sc_last_report_mutex);
            // §REVIEW-1118B：鎖內再讀一次時間戳，並在同一把鎖裡 WriteFile。
            // 真實注入會在自己的 WriteFile 之前先改時間戳；這裡看得到就不要寫。
            // 否則兩支 handle 進同一個循序佇列，後完成的 keepalive 會把短按蓋回舊快照。
            // VipleSCHidWrite 只做 WriteFile，不會再拿這把鎖，也不會回呼這裡。
            nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            lastReal = inp->sc_last_real_inject_us.load(std::memory_order_relaxed);
            if ((nowUs - lastReal) > 500000) {
              lastKeepaliveUs = nowUs;
              memcpy(buf, inp->sc_last_report, sizeof(buf));
              // §SC-HID WP2.2：重放最後一筆真實 report 的「原 id」（0x45 或經 Puck 的
              // 0x42），不再硬改成 0x45；本 session 尚無真實資料（byte0 仍為 0）才用
              // 中性零值 0x45。快照只在 0x45／0x42 更新，所以 byte0 不會是未宣告的 id。
              if (buf[0] != 0x45 && buf[0] != 0x42) {
                memset(buf, 0, sizeof(buf));
                buf[0] = 0x45;  // 中性 idle report（本 session 尚無真實資料）
              }
              wr = VipleSCHidWrite(poll_h, buf, sizeof(buf));
              wrote = true;
            }
          }
          if (wrote && wr == 1) {
            inp->sc_keepalive_count.fetch_add(1, std::memory_order_relaxed);
            if (!keepaliveLogged) {
              keepaliveLogged = true;
              BOOST_LOG(info) << "[SC-HID] Keepalive active (4Hz idle replay of last real report, id=0x"
                              << util::hex(buf[0]).to_string_view()
                              << "; suppressed while real input flows)";
            }
          }
          else if (wrote && wr < 0) {
            // §SC-HID Round 1（審查修正 major）：keepalive 寫入回 fatal（裝置
            // 消失：1167/2/6/995/433/55）——舊碼只有 input 端的寫入會 close/
            // reopen，poll 執行緒抱著死 handle 每 250 ms 失敗一次直到 session
            // 結束。這裡同樣關掉，交給既有 reopen 退避（從快速重試窗口起算）。
            // log 與關 handle 留在鎖外。
            BOOST_LOG(warning) << "[SC-HID] Poll-thread: keepalive write fatal, closing handle for reopen: "
                               << VipleSCHidWriteDiag();
            VipleSCHidClose(poll_h);
            poll_h = nullptr;
            notify_fail_streak = 0;
            reopen_fail_streak = 0;
            reopen_cooldown = 0;
          }
          // wr==0（可恢復失敗）：保留 handle；wr==2 不可能（buf[0] 已保證是 0x45/0x42）。
        }
      }

      // One-shot reconnect at t ≈ 500 ms: forces Steam to re-enumerate the
      // virtual device and re-run GetControllerInfo after the proxy is active.
      if (!reconnect_done && ++iter >= 25) {
        reconnect_done = true;
        BOOST_LOG(info) << "[SC-HID] Triggering device reconnect to reset Steam GetControllerInfo";
        if (poll_h) { VipleSCHidClose(poll_h); poll_h = nullptr; }
        int rc = VipleSCHidForceReconnect();
        BOOST_LOG(info) << "[SC-HID] Device reconnect result=" << rc;
        // 逐筆 op 行的配額從這裡重算：reconnect 前的 500 ms 就有十幾到三十幾筆，會把配額用完，
        // 而要對帳的握手（Steam 重新列舉後重跑 GetControllerInfo）全在這之後。
        feature_log_left = kFeatureLogBudget;
        feature_log_muted = 0;
        // §SC-REOPEN-BACKOFF-FIX (review batch 2)：reconnect 後重置退避，
        // 重啟快速重試窗口——PnP 重新列舉通常 <500ms 完成，poll handle
        // 要能立刻接回。
        reopen_fail_streak = 0;
        reopen_cooldown = 0;
        if (rc) {
          poll_h = VipleSCHidOpenDirect();
          if (poll_h) {
            BOOST_LOG(info) << "[SC-HID] Poll handle reopened post-reconnect: " << VipleSCHidLastDiag();
          }
          else {
            // §SC-HID WP2.3：reconnect 後立刻開不到通常只是 PnP 還在重新列舉，
            // 迴圈的快速重試會接手；仍印一次（新 streak 的首次），並標記 streak
            // 已起算，避免迴圈再印一次。
            reopen_fail_streak = 1;
            BOOST_LOG(warning) << "[SC-HID] Poll handle reopen post-reconnect failed (fast retry follows): "
                               << VipleSCHidLastDiag();
          }
        }
      }

      // §SC-HID WP2.3：10 s 一次、內容有變才印的 write stats。
      if (std::chrono::steady_clock::now() >= next_stats_at) {
        // 以「現在」為基準重設，避免 poll 執行緒被卡住（休眠／debugger）後連續補印多輪。
        next_stats_at = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        // driver Feature 0x05 只在這裡（每 10 s、poll 執行緒）讀一次，不進 20 ms
        // 熱路徑。handle 目前關著或這次讀失敗都沿用上一次成功快照（final stats 才有
        // 最後已知值），只更新 err 供判讀。
        if (poll_h) {
          VipleSCHidDrvStats ds {};
          unsigned long derr = 0;
          if (VipleSCHidReadDriverStats(poll_h, &ds, &derr) == 1) {
            inp->sc_last_drv_stats = ds;
            inp->sc_last_drv_stats_valid = true;
            inp->sc_last_drv_stats_err = 0;
          } else {
            inp->sc_last_drv_stats_err = derr;   // 保留舊快照；valid 維持既有值
          }
        }
        std::string line = inp->sc_hid_stats_line() + " | "
          + sc_hid_drv_stats_str(inp->sc_last_drv_stats, inp->sc_last_drv_stats_valid, inp->sc_last_drv_stats_err);
        if (line != last_stats_line) {
          last_stats_line = line;
          BOOST_LOG(info) << "[SC-HID] write stats(10s): " << line;
        }
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    if (poll_h) VipleSCHidClose(poll_h);
    BOOST_LOG(info) << "[SC-HID] Polling thread exited";
  }

  // §SC-HID Round 1：啟動 poll 執行緒的唯一入口（alloc 的 eager-poll 與
  // ensure_sc_hid_handle 的 fallback 共用）。啟動前一刻取 process 級統計快照當
  // 本 session 的 baseline、標記 started（final stats 的印出條件）。
  static void start_sc_hid_poll_thread(std::shared_ptr<input_t> &input) {
    VipleSCHidGetStats(&input->sc_stats_baseline);
    input->sc_poll_thread_started = true;
    input->sc_hid_thread_active.store(true);
    std::weak_ptr<input_t> weak = input;
    input->sc_hid_poll_thread = std::thread([weak]() { sc_hid_poll_loop(std::move(weak)); });
  }

  // §SC-HID eager-poll 2026-07-02：lazy-open 虛擬裝置 handle——input 與
  // feature-response 兩條路徑共用。回應交付不能依賴「input 先來過」：
  // 實體控制器閒置入睡時不吐 0x45，但 Steam 的 GetControllerInfo 握手
  // （feature 流量）照常發生，回應必須能在零 input 的情況下送進 driver。
  static bool ensure_sc_hid_handle(std::shared_ptr<input_t> &input) {
    if (input->sc_hid_handle) {
      return true;
    }
    input->sc_hid_handle = VipleSCHidOpen();
    if (!input->sc_hid_handle) {
      // Empty diag = throttled attempt (VipleSCHidOpen retries at most every
      // 5 s); only log real probe trails or the log drowns at report rate.
      const char* diag = VipleSCHidLastDiag();
      if (diag[0] != '\0') {
        BOOST_LOG(warning) << "[SC-HID] Virtual Steam Controller device not found: " << diag;
      }
      return false;
    }
    // Include the probe trail on success too — it records which strategy
    // (setupdi vs cfgmgr fallback) and which access mode finally worked.
    BOOST_LOG(info) << "[SC-HID] Virtual Steam Controller device opened: " << VipleSCHidLastDiag();

    // Fallback（正常情況 poll thread 已於 session alloc 啟動）。
    if (!input->sc_hid_thread_active.load()) {
      start_sc_hid_poll_thread(input);
    }
    return true;
  }

  void passthrough_sc_hid_input(std::shared_ptr<input_t> &input, PSS_SC_HID_INPUT_PACKET packet) {
    // §REVIEW-1224 S2-5：和其他手把一樣照 controller 設定；要在下面記下「client 有實體手把」之前擋掉，虛擬裝置才不會被啟用
    if (!config::input.controller) {
      return;
    }

    // §SC-HID-GATE：client 的實體手把在送 report：讓 poll 執行緒把虛擬裝置啟用；啟用完成之前的 report 丟掉
    input->sc_client_evidence.store(true, std::memory_order_relaxed);
    if (!input->sc_dev_ready.load(std::memory_order_relaxed)) {
      return;
    }
    if (!ensure_sc_hid_handle(input)) {
      return;
    }

    // §REVIEW-1118B：不在這裡輪詢 feature。poll 執行緒每 20 ms 已經用另一個 handle 做同一件事，
    // 輸入執行緒再同步 HidD_GetFeature 會擋到同一條 task pool 上的滑鼠與鍵盤。
    // feature 回應交付之後那一次 poll_sc_hid_notify 留著，握手鏈還是緊的。

    // §REVIEW-1118B：0x45／0x42 才會進裝置。先在鎖內更新時間戳與快照，WriteFile 留在鎖外，
    // 避免每筆 report 都把 poll 執行緒擋在這把鎖上。其他 id（VipleSCHidWrite 回 2、不碰裝置）不寫進快照。
    // 寫入失敗時時間戳已經更新，keepalive 會多靜音約 500 ms，之後重放的是這一筆沒寫進裝置的 report。
    const uint8_t report_id = packet->data[0];
    if (report_id == 0x45 || report_id == 0x42) {
      const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
      std::lock_guard<std::mutex> lk(input->sc_last_report_mutex);
      input->sc_last_real_inject_us.store(now_us, std::memory_order_relaxed);
      memcpy(input->sc_last_report, packet->data, sizeof(input->sc_last_report));
      input->held.raw_pad(input->current_via);
    }

    // All 0x55000009 packets carry live SC input reports. VipleSCHidWrite injects
    // 0x45 / 0x42 (the gen-2 gamepad report, direct / via Puck) and returns 2 for
    // any other report id the virtual device does not declare (e.g. 0x43
    // battery) without touching the device. Feature *responses* no longer come
    // on this magic — they arrive on SS_SC_HID_FEATURE_MAGIC.
    int wr = VipleSCHidWrite(input->sc_hid_handle, packet->data, 64);
    if (wr == 1) {
      // §SC-HID WP2.2：只有真的寫進裝置（wr==1）才算注入。舊碼 `wr > 0` 把
      // skip（當時也回 1）當成注入：keepalive 快取被未宣告的 report 覆蓋、
      // "First report injected" 印在從未到達裝置的封包上（F17 的假陽性來源）。
      // Log first successful injection as positive evidence of end-to-end flow.
      // 時間戳與快照已在 WriteFile 之前寫入（見上面），這裡不再寫第二次。
      if (!input->sc_first_inject_logged) {
        input->sc_first_inject_logged = true;
        BOOST_LOG(info) << "[SC-HID] First report injected (id=0x"
                        << util::hex(packet->data[0]).to_string_view() << ")";
      }
    }
    else if (wr == 2) {
      // §SC-HID WP2.2：未宣告的 report id（0x43 電量、0x46/0x79 無線狀態、0x7B
      // 遙測…）——client 本輪已改為只轉發 state report，這裡若還大量出現代表
      // 兩端 id 白名單沒對齊。節流：前 3 筆 + 每 1000 筆一次（session 級計數）。
      if (++input->sc_write_skip_count <= 3 || input->sc_write_skip_count % 1000 == 0) {
        BOOST_LOG(warning) << "[SC-HID] Skipped undeclared report id=0x"
                           << util::hex(packet->data[0]).to_string_view()
                           << " (session skips=" << input->sc_write_skip_count << "): "
                           << VipleSCHidWriteDiag();
      }
    }
    else if (wr < 0) {
      // Fatal (device gone) — close and let the next packet lazy re-open.
      BOOST_LOG(warning) << "[SC-HID] Write fatal, reopening: " << VipleSCHidWriteDiag();
      VipleSCHidClose(input->sc_hid_handle);
      input->sc_hid_handle = nullptr;
    }
    else {
      // Recoverable failure (e.g. HIDClass parameter rejection) — KEEP the
      // handle (closing on every failure caused a reopen storm that dropped
      // all input). Rate-limit: reports arrive at ~100-266 Hz. 計數改
      // per-session（input_t 成員），跨 session 不再累積。
      if (++input->sc_write_fail_count <= 3 || input->sc_write_fail_count % 500 == 0) {
        BOOST_LOG(warning) << "[SC-HID] Write failed (keeping handle, id=0x"
                           << util::hex(packet->data[0]).to_string_view()
                           << "): " << VipleSCHidWriteDiag();
      }
    }
  }

  // §SC-HID Phase 2C：client 經 SS_SC_HID_FEATURE_MAGIC (0x55000008) 回傳實體 SC 的
  // feature 回應 → 交付給 driver（WriteFile output 0x04）→ Steam GET_FEATURE(0x01) 取走。
  void passthrough_sc_hid_feature(std::shared_ptr<input_t> &input, PSS_SC_HID_FEATURE_PACKET packet) {
    // §REVIEW-1224 S2-5：同 passthrough_sc_hid_input
    if (!config::input.controller) {
      return;
    }

    // §SC-HID eager-poll 2026-07-02：改為自行 lazy-open——舊註解「feature
    // 回應總在 input 之後」在控制器睡眠情境不成立（只有握手、沒有 input），
    // 早退會把 client 轉發回來的實體 SC 回應整批丟掉。
    // §SC-HID-GATE：client 開場的暖機查詢有回應＝它有實體手把（睡著的也會回）：讓 poll 執行緒把虛擬裝置啟用。
    // 啟用完成之前到的回應丟掉——Steam 看到裝置出現之後會自己重跑一次握手
    input->sc_client_evidence.store(true, std::memory_order_relaxed);
    if (!input->sc_dev_ready.load(std::memory_order_relaxed)) {
      return;
    }
    if (!ensure_sc_hid_handle(input)) {
      return;
    }
    int dr = VipleSCHidDeliverResponse(input->sc_hid_handle, packet->seq, packet->data, 64);
    BOOST_LOG(info) << "[SC-HID] Feature response delivered: seq=" << (unsigned)packet->seq
                    << " reportId=0x" << util::hex(packet->reportId).to_string_view()
                    << " result=" << dr;
    // 順手再 poll 一次 notify（Steam 可能在等回應後緊接著下一個 op）。
    poll_sc_hid_notify(input);
  }
#endif

  void passthrough(std::shared_ptr<input_t> &input, PNV_MULTI_CONTROLLER_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';

      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];

    // §VR-PADMODE-SLOT：每個非靜止的狀態都算「有在用」（搖桿留一點漂移空間）
    const bool active_state = packet->buttonFlags != 0 || packet->buttonFlags2 != 0 ||
                              packet->leftTrigger > 8 || packet->rightTrigger > 8 ||
                              std::abs((int) packet->leftStickX) > 6000 || std::abs((int) packet->leftStickY) > 6000 ||
                              std::abs((int) packet->rightStickX) > 6000 || std::abs((int) packet->rightStickY) > 6000;

    if (gamepad.parked) {
      if (!(packet->activeGamepadMask & (1 << packet->controllerNumber))) {
        gamepad.parked = false;  // client 移除了它，不必再插回
        return;
      }
      if (!active_state) {
        return;
      }
      auto id = alloc_id(gamepadMask);
      if (id < 0) {
        return;
      }
      if (platf::alloc_gamepad(platf_input, {id, (uint8_t) packet->controllerNumber}, gamepad.arrival, input->feedback_queue)) {
        free_id(gamepadMask, id);
        return;
      }
      gamepad.id = id;
      gamepad.parked = false;
      gamepad.gamepad_state = {};
      gamepad.back_button_state = button_state_e::NONE;
      gamepad.home_held = false;
      BOOST_LOG(info) << "[VIPLE-VR-PADMODE] client gamepad " << (int) packet->controllerNumber
                      << " sent input, plugged back in as pad=" << id;
    }

    // If this is an event for a new gamepad, create the gamepad now. Ideally, the client would
    // send a controller arrival instead of this but it's still supported for legacy clients.
    if ((packet->activeGamepadMask & (1 << packet->controllerNumber)) && gamepad.id < 0) {
      auto id = alloc_id(gamepadMask);
      if (id < 0) {
        return;
      }

      if (platf::alloc_gamepad(platf_input, {id, (uint8_t) packet->controllerNumber}, {}, input->feedback_queue)) {
        free_id(gamepadMask, id);
        return;
      }

      gamepad.id = id;
    } else if (!(packet->activeGamepadMask & (1 << packet->controllerNumber)) && gamepad.id >= 0) {
      // If this is the final event for a gamepad being removed, free the gamepad and return.
      // §REVIEW-1215 R003：移除時一併取消 BACK→HOME 延遲任務、清掉按鍵狀態，
      // 不然之後同一個 slot 重新配置手把時，舊任務會對新手把按 HOME／放開 BACK。
      if (gamepad.back_timeout_id) {
        task_pool.cancel(gamepad.back_timeout_id);
        gamepad.back_timeout_id = nullptr;
      }
      gamepad.back_button_state = button_state_e::NONE;
      gamepad.home_held = false;
      gamepad.gamepad_state = {};
      free_gamepad(platf_input, gamepad.id);
      gamepad.id = -1;
      input->held.pad_gone(packet->controllerNumber);
      return;
    }

    // If this gamepad has not been initialized, ignore it.
    // This could happen when platf::alloc_gamepad fails
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    std::uint16_t bf = packet->buttonFlags;
    std::uint32_t bf2 = packet->buttonFlags2;
    platf::gamepad_state_t gamepad_state {
      bf | (bf2 << 16),
      packet->leftTrigger,
      packet->rightTrigger,
      packet->leftStickX,
      packet->leftStickY,
      packet->rightStickX,
      packet->rightStickY
    };

    auto bf_new = gamepad_state.buttonFlags;
    switch (gamepad.back_button_state) {
      case button_state_e::UP:
        if (!(platf::BACK & bf_new)) {
          gamepad.back_button_state = button_state_e::NONE;
        }
        gamepad_state.buttonFlags &= ~platf::BACK;
        break;
      case button_state_e::DOWN:
        if (platf::BACK & bf_new) {
          gamepad.back_button_state = button_state_e::NONE;
        }
        gamepad_state.buttonFlags |= platf::BACK;
        break;
      case button_state_e::NONE:
        break;
    }
    if (gamepad.home_held) {
      gamepad_state.buttonFlags |= platf::HOME;
    }

    bf = gamepad_state.buttonFlags ^ gamepad.gamepad_state.buttonFlags;
    bf_new = gamepad_state.buttonFlags;

    if (platf::BACK & bf) {
      if (platf::BACK & bf_new) {
        // Don't emulate home button if timeout < 0
        if (config::input.back_button_timeout >= 0ms) {
          // §REVIEW-1215 R003：捕捉排程當下的 gamepad.id；延遲任務執行時若這個 slot 已被移除或
          // 換成別支手把（id 不同），就不要動它。
          auto f = [input, controller = packet->controllerNumber, pad_id = gamepad.id]() {
            auto &gamepad = input->gamepads[controller];
            if (gamepad.id != pad_id) {
              return;
            }

            auto &state = gamepad.gamepad_state;

            // Force the back button up
            gamepad.back_button_state = button_state_e::UP;
            state.buttonFlags &= ~platf::BACK;
            platf::gamepad_update(platf_input, gamepad.id, state);

            // Press Home button
            state.buttonFlags |= platf::HOME;
            platf::gamepad_update(platf_input, gamepad.id, state);
            gamepad.home_held = true;
            gamepad.back_timeout_id = nullptr;

            // Release the Home button a short time later to allow the input to be detected.
            // 原本在這裡睡 100 ms：輸入只有這一條執行緒，每個 client 的滑鼠與按鍵都跟著停
            task_pool.pushDelayed([input, controller, pad_id]() {
              auto &gamepad = input->gamepads[controller];
              if (gamepad.id != pad_id || !gamepad.home_held) {
                return;
              }
              gamepad.home_held = false;
              gamepad.gamepad_state.buttonFlags &= ~platf::HOME;
              platf::gamepad_update(platf_input, gamepad.id, gamepad.gamepad_state);
            },
                                  100ms);
          };

          gamepad.back_timeout_id = task_pool.pushDelayed(std::move(f), config::input.back_button_timeout).task_id;
        }
      } else if (gamepad.back_timeout_id) {
        task_pool.cancel(gamepad.back_timeout_id);
        gamepad.back_timeout_id = nullptr;
      }
    }

    platf::gamepad_update(platf_input, gamepad.id, gamepad_state);

    gamepad.gamepad_state = gamepad_state;
    if (active_state) {
      gamepad.seen_input = true;
    }
    const bool off_centre = gamepad_state.buttonFlags || gamepad_state.lt || gamepad_state.rt ||
                            gamepad_state.lsX || gamepad_state.lsY || gamepad_state.rsX || gamepad_state.rsY;
    input->held.pad(packet->controllerNumber, off_centre, input->current_via);
  }

  /**
   * @brief §INPUT-RECONNECT-RELEASE（SV-R078）：放開這一場在控制連線斷掉之前按著的鍵、滑鼠鍵、手把與觸控。
   * @details client 在斷線期間放開的那幾則已經丟了（重現順序與規則在 held_inputs.h）。每一樣都照「收到那則放開」的
   * 同一條路做，所以別台 client 正按著的、斷線期間經備援按下的都不受影響。只在輸入執行緒呼叫。
   */
  void release_lost_now(std::shared_ptr<input_t> &input) {
    const auto lost = input->held.take_lost();

    std::size_t keys = 0;
    for (const auto kpid : lost.keys) {
      const auto it = key_press.find(kpid);
      if (it == key_press.end() || !it->second) {
        continue;  // 別的場次已經放開了
      }
      // repeat_key 下一次醒來看到沒按著就自己停，不必在這裡取消（排著的可能是別的鍵）
      it->second = false;
      send_key_and_modifiers(vk_from_kpid(kpid), true, flags_from_kpid(kpid), 0);
      ++keys;
    }
    refresh_shortcut_flags(*input);

    std::size_t buttons = 0;
    for (const int button : lost.buttons) {
      if (button > 0 && button < (int) mouse_press.size()) {
        if (!mouse_press[button]) {
          continue;
        }
        mouse_press[button] = false;
      }
      platf::button_mouse(platf_input, button, true);
      ++buttons;
    }
    sync_mouse_down_mask(*input);  // §CLIENT-CURSOR（Linux／KMS 量測）：重連放開之後複本跟著更新

    std::size_t pads = 0;
    for (const int slot : lost.pads) {
      if (slot >= (int) input->gamepads.size() || input->gamepads[slot].id < 0) {
        continue;
      }
      auto &gamepad = input->gamepads[slot];
      // 長按 BACK 變 HOME 的計時也要停：BACK 已經當成放開了
      if (gamepad.back_timeout_id) {
        task_pool.cancel(gamepad.back_timeout_id);
        gamepad.back_timeout_id = nullptr;
      }
      gamepad.back_button_state = button_state_e::NONE;
      gamepad.home_held = false;
      gamepad.gamepad_state = {};
      platf::gamepad_update(platf_input, gamepad.id, gamepad.gamepad_state);
      ++pads;
    }
    for (const int slot : lost.pad_touches) {
      if (slot >= (int) input->gamepads.size() || input->gamepads[slot].id < 0) {
        continue;
      }
      platf::gamepad_touch(platf_input, platf::gamepad_touch_t {{input->gamepads[slot].id, (std::uint8_t) slot}, LI_TOUCH_EVENT_CANCEL_ALL, 0, 0.0f, 0.0f, 0.0f});
    }

    if (lost.contacts) {
      platf::release_client_buttons(input->client_context.get());
    }

#ifdef _WIN32
    if (lost.raw_pad) {
      // 虛擬 Steam Controller：閒置時會一直重放最後一筆真實報告，那一筆是斷線前的，按著的鍵會跟著重放。
      // 清成「還沒有真實資料」，之後重放的就是中性報告；實體手把一有動作就會送新的一筆來
      std::lock_guard<std::mutex> lk(input->sc_last_report_mutex);
      memset(input->sc_last_report, 0, sizeof(input->sc_last_report));
    }
#endif

    BOOST_LOG(info) << "[VIPLE-INPUT] control reconnect: released keys="sv << keys << " buttons="sv << buttons << " pads="sv << pads
                    << " contacts="sv << (lost.contacts || !lost.pad_touches.empty()) << " rawPad="sv << lost.raw_pad;
  }

  enum class batch_result_e {
    batched,  ///< This entry was batched with the source entry
    not_batchable,  ///< Not eligible to batch but continue attempts to batch
    terminate_batch,  ///< Stop trying to batch with this entry
  };

  /**
   * @brief Batch two relative mouse messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_REL_MOUSE_MOVE_PACKET dest, PNV_REL_MOUSE_MOVE_PACKET src) {
    short deltaX;
    short deltaY;

    // VipleStream: §S.3 __builtin_add_overflow returns true *on* overflow; the
    // previous `!` inverted the test, terminating the batch on every safe add
    // and silently merging on overflow. Drop the negation so we batch the
    // common (no-overflow) case and only bail when the result would wrap.
    if (__builtin_add_overflow(util::endian::big(dest->deltaX), util::endian::big(src->deltaX), &deltaX)) {
      return batch_result_e::terminate_batch;
    }
    if (__builtin_add_overflow(util::endian::big(dest->deltaY), util::endian::big(src->deltaY), &deltaY)) {
      return batch_result_e::terminate_batch;
    }

    // Take the sum of deltas
    dest->deltaX = util::endian::big(deltaX);
    dest->deltaY = util::endian::big(deltaY);
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two absolute mouse messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_ABS_MOUSE_MOVE_PACKET dest, PNV_ABS_MOUSE_MOVE_PACKET src) {
    // Batching must only happen if the reference width and height don't change
    if (dest->width != src->width || dest->height != src->height) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest absolute position
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two vertical scroll messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_SCROLL_PACKET dest, PNV_SCROLL_PACKET src) {
    short scrollAmt;

    // VipleStream: §S.3 see batch(PNV_REL_MOUSE_MOVE_PACKET) above; drop `!`.
    if (__builtin_add_overflow(util::endian::big(dest->scrollAmt1), util::endian::big(src->scrollAmt1), &scrollAmt)) {
      return batch_result_e::terminate_batch;
    }

    // Take the sum of delta
    dest->scrollAmt1 = util::endian::big(scrollAmt);
    dest->scrollAmt2 = util::endian::big(scrollAmt);
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two horizontal scroll messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  /// §LAT-2D：累計位移本來就包含之前所有的移動，合併＝留下比較新的那一筆
  batch_result_e batch(PSS_REL_MOUSE_CUM_PACKET dest, PSS_REL_MOUSE_CUM_PACKET src) {
    if ((int32_t) (util::endian::little(src->seq) - util::endian::little(dest->seq)) > 0) {
      *dest = *src;
    }
    return batch_result_e::batched;
  }

  batch_result_e batch(PSS_HSCROLL_PACKET dest, PSS_HSCROLL_PACKET src) {
    short scrollAmt;

    // VipleStream: §S.3 see batch(PNV_REL_MOUSE_MOVE_PACKET) above; drop `!`.
    if (__builtin_add_overflow(util::endian::big(dest->scrollAmount), util::endian::big(src->scrollAmount), &scrollAmt)) {
      return batch_result_e::terminate_batch;
    }

    // Take the sum of delta
    dest->scrollAmount = util::endian::big(scrollAmt);
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two controller state messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_MULTI_CONTROLLER_PACKET dest, PNV_MULTI_CONTROLLER_PACKET src) {
    // Do not allow batching if the active controllers change
    if (dest->activeGamepadMask != src->activeGamepadMask) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Do not allow batching if the button state changes on this controller
    if (dest->buttonFlags != src->buttonFlags || dest->buttonFlags2 != src->buttonFlags2) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two touch messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_TOUCH_PACKET dest, PSS_TOUCH_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Don't batch beyond state changing events
    if (src->eventType != LI_TOUCH_EVENT_MOVE &&
        src->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Batched events must be the same pointer ID
    if (dest->pointerId != src->pointerId) {
      return batch_result_e::not_batchable;
    }

    // The pointer must be in the same state
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two pen messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_PEN_PACKET dest, PSS_PEN_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Batched events must be the same type
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Do not allow batching if the button state changes
    if (dest->penButtons != src->penButtons) {
      return batch_result_e::terminate_batch;
    }

    // Do not batch beyond tool changes
    if (dest->toolType != src->toolType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two controller touch messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_CONTROLLER_TOUCH_PACKET dest, PSS_CONTROLLER_TOUCH_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Don't batch beyond state changing events
    if (src->eventType != LI_TOUCH_EVENT_MOVE &&
        src->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Batched events must be the same pointer ID
    if (dest->pointerId != src->pointerId) {
      return batch_result_e::not_batchable;
    }

    // The pointer must be in the same state
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two controller motion messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_CONTROLLER_MOTION_PACKET dest, PSS_CONTROLLER_MOTION_PACKET src) {
    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Batched events must be the same sensor
    if (dest->motionType != src->motionType) {
      return batch_result_e::not_batchable;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two input messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_INPUT_HEADER dest, PNV_INPUT_HEADER src) {
    // We can only batch if the packet types are the same
    if (dest->magic != src->magic) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch certain message types
    switch (util::endian::little(dest->magic)) {
      case MOUSE_MOVE_REL_MAGIC_GEN5:
        return batch((PNV_REL_MOUSE_MOVE_PACKET) dest, (PNV_REL_MOUSE_MOVE_PACKET) src);
      case MOUSE_MOVE_ABS_MAGIC:
        return batch((PNV_ABS_MOUSE_MOVE_PACKET) dest, (PNV_ABS_MOUSE_MOVE_PACKET) src);
      case SCROLL_MAGIC_GEN5:
        return batch((PNV_SCROLL_PACKET) dest, (PNV_SCROLL_PACKET) src);
      case SS_HSCROLL_MAGIC:
        return batch((PSS_HSCROLL_PACKET) dest, (PSS_HSCROLL_PACKET) src);
      case SS_MOUSE_MOVE_REL_CUM_MAGIC:
        return batch((PSS_REL_MOUSE_CUM_PACKET) dest, (PSS_REL_MOUSE_CUM_PACKET) src);
      case MULTI_CONTROLLER_MAGIC_GEN5:
        return batch((PNV_MULTI_CONTROLLER_PACKET) dest, (PNV_MULTI_CONTROLLER_PACKET) src);
      case SS_TOUCH_MAGIC:
        return batch((PSS_TOUCH_PACKET) dest, (PSS_TOUCH_PACKET) src);
      case SS_PEN_MAGIC:
        return batch((PSS_PEN_PACKET) dest, (PSS_PEN_PACKET) src);
      case SS_CONTROLLER_TOUCH_MAGIC:
        return batch((PSS_CONTROLLER_TOUCH_PACKET) dest, (PSS_CONTROLLER_TOUCH_PACKET) src);
      case SS_CONTROLLER_MOTION_MAGIC:
        return batch((PSS_CONTROLLER_MOTION_PACKET) dest, (PSS_CONTROLLER_MOTION_PACKET) src);
      default:
        // Not a batchable message type
        return batch_result_e::terminate_batch;
    }
  }

  /**
   * @brief Called on a thread pool thread to process an input message.
   * @param input The input context pointer.
   */
  void passthrough_next_message(std::shared_ptr<input_t> input) {
    std::list<input_t::queued_input_t> local_queue;

    // Lock the input queue just long enough to grab all pending events.
    // This avoids all lock contention during the potentially lengthy O(N^2)
    // batching process and allows the network thread to keep receiving inputs.
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);

      // If all entries have already been processed, nothing to do
      if (input->input_queue.empty()) {
        return;
      }

      // Move everything to a local queue and release the lock instantly
      local_queue = std::move(input->input_queue);
    }

    // §INPUT-QUEUE-LAG 診斷（2026-09-21 鍵鼠斷續事故）：從 control 執行緒入佇列到
    // task_pool 取出的等待時間。task_pool 只有一條執行緒，被別的任務（SendInput 卡在
    // LL hook、SC-HID driver I/O、其他 pushDelayed 工作）擋住時這裡會看到。
    const auto q_pick_ts = std::chrono::steady_clock::now();
    int64_t q_wait_us = 0;
    const size_t batch_sz = local_queue.size();
    if (!local_queue.empty()) {
      q_wait_us = std::chrono::duration_cast<std::chrono::microseconds>(q_pick_ts - local_queue.front().at).count();
      const auto lagMs = q_wait_us / 1000;
      if (lagMs >= 50) {
        BOOST_LOG(info) << "[VIPLE-INPUT-QUEUE-LAG] oldest input waited " << lagMs << " ms in task_pool queue (batch of "
                        << local_queue.size() << ")";
      }
    }

    // Process all events we managed to grab
    while (!local_queue.empty()) {
      // Pop off the first entry, which we will send
      auto entry = std::move(local_queue.front());
      local_queue.pop_front();

      if (entry.data.empty()) {
        release_lost_now(input);  // §INPUT-RECONNECT-RELEASE：標記之前的都處理完了，之後的是新連線的
        continue;
      }
      PNV_INPUT_HEADER payload = (PNV_INPUT_HEADER) entry.data.data();

      // Try to batch with remaining items on the local queue
      auto i = local_queue.begin();
      while (i != local_queue.end()) {
        auto &batchable_entry = *i;  // §REVIEW-1111：原本每比一次就複製一份封包
        if (batchable_entry.data.empty()) {
          break;  // 重連標記：後面的屬於新連線，不可併到前面來
        }
        auto batchable_payload = (PNV_INPUT_HEADER) batchable_entry.data.data();

        auto batch_result = batch(payload, batchable_payload);
        if (batch_result == batch_result_e::terminate_batch) {
          // Stop batching
          break;
        } else if (batch_result == batch_result_e::batched) {
          // Erase this entry since it was batched
          entry.via = batchable_entry.via;  // 併完的內容是後到的那一則，來源也跟著它
          i = local_queue.erase(i);
        } else {
          // We couldn't batch this entry, but try to batch later entries.
          i++;
        }
      }

      input->current_via = entry.via;

      // Print the final input packet
      input::print((void *) payload);

      // Send the batched input to the OS
      switch (util::endian::little(payload->magic)) {
        case MOUSE_MOVE_REL_MAGIC_GEN5:
          passthrough(input, (PNV_REL_MOUSE_MOVE_PACKET) payload);
          break;
        case SS_MOUSE_MOVE_REL_CUM_MAGIC:  // §LAT-2D
          passthrough(input, (PSS_REL_MOUSE_CUM_PACKET) payload);
          break;
        case MOUSE_MOVE_ABS_MAGIC:
          passthrough(input, (PNV_ABS_MOUSE_MOVE_PACKET) payload);
          break;
        case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
        case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
          passthrough(input, (PNV_MOUSE_BUTTON_PACKET) payload);
          break;
        case SCROLL_MAGIC_GEN5:
          passthrough(input, (PNV_SCROLL_PACKET) payload);
          break;
        case SS_HSCROLL_MAGIC:
          passthrough(input, (PSS_HSCROLL_PACKET) payload);
          break;
        case KEY_DOWN_EVENT_MAGIC:
        case KEY_UP_EVENT_MAGIC:
          passthrough(input, (PNV_KEYBOARD_PACKET) payload);
          break;
        case UTF8_TEXT_EVENT_MAGIC:
          passthrough((PNV_UNICODE_PACKET) payload);
          break;
        case MULTI_CONTROLLER_MAGIC_GEN5:
          passthrough(input, (PNV_MULTI_CONTROLLER_PACKET) payload);
          break;
        case SS_TOUCH_MAGIC:
          passthrough(input, (PSS_TOUCH_PACKET) payload);
          break;
        case SS_PEN_MAGIC:
          passthrough(input, (PSS_PEN_PACKET) payload);
          break;
        case SS_CONTROLLER_ARRIVAL_MAGIC:
          passthrough(input, (PSS_CONTROLLER_ARRIVAL_PACKET) payload);
          break;
        case SS_CONTROLLER_TOUCH_MAGIC:
          passthrough(input, (PSS_CONTROLLER_TOUCH_PACKET) payload);
          break;
        case SS_CONTROLLER_MOTION_MAGIC:
          passthrough(input, (PSS_CONTROLLER_MOTION_PACKET) payload);
          break;
        case SS_CONTROLLER_BATTERY_MAGIC:
          passthrough(input, (PSS_CONTROLLER_BATTERY_PACKET) payload);
          break;
#ifdef _WIN32
        case SS_SC_HID_INPUT_MAGIC:
          passthrough_sc_hid_input(input, (PSS_SC_HID_INPUT_PACKET) payload);
          break;
        case SS_SC_HID_FEATURE_MAGIC:
          passthrough_sc_hid_feature(input, (PSS_SC_HID_FEATURE_PACKET) payload);
          break;
#endif
      }
    }

    if (batch_sz > 0) {
      const auto exec_end = std::chrono::steady_clock::now();
      const auto exec_us = std::chrono::duration_cast<std::chrono::microseconds>(exec_end - q_pick_ts).count();
      static std::mutex s_in_mtx;
      static std::vector<int64_t> s_q_samples, s_exec_samples;
      static std::chrono::steady_clock::time_point s_win_start {};
      static uint32_t s_q_over5ms = 0, s_q_over20ms = 0;
      static int64_t s_q_max = 0, s_exec_max = 0;
      static size_t s_batch_max = 0;
      {
        std::lock_guard lk {s_in_mtx};
        if (s_win_start == std::chrono::steady_clock::time_point {}) {
          s_win_start = exec_end;
          s_q_samples.reserve(4096);
          s_exec_samples.reserve(4096);
        }
        if (s_q_samples.size() < 8192) {
          s_q_samples.push_back(q_wait_us);
          s_exec_samples.push_back(exec_us);
        }
        if (q_wait_us > s_q_max) {
          s_q_max = q_wait_us;
        }
        if (exec_us > s_exec_max) {
          s_exec_max = exec_us;
        }
        if (batch_sz > s_batch_max) {
          s_batch_max = batch_sz;
        }
        if (q_wait_us >= 5000) {
          ++s_q_over5ms;
        }
        if (q_wait_us >= 20000) {
          ++s_q_over20ms;
        }
        if (exec_end - s_win_start >= std::chrono::seconds(10) && !s_q_samples.empty()) {
          std::sort(s_q_samples.begin(), s_q_samples.end());
          std::sort(s_exec_samples.begin(), s_exec_samples.end());
          const auto n = s_q_samples.size();
          const auto qpct = [&](double p) -> int64_t { return s_q_samples[static_cast<size_t>((n - 1) * p)]; };
          const auto epct = [&](double p) -> int64_t { return s_exec_samples[static_cast<size_t>((n - 1) * p)]; };
          BOOST_LOG(info) << "[VIPLE-INPUT-LAT10] n=" << n
                          << " q_p50=" << qpct(0.50) << "us"
                          << " q_p95=" << qpct(0.95) << "us"
                          << " q_p99=" << qpct(0.99) << "us"
                          << " q_max=" << s_q_max << "us"
                          << " q_over5ms=" << s_q_over5ms
                          << " q_over20ms=" << s_q_over20ms
                          << " exec_p50=" << epct(0.50) << "us"
                          << " exec_p99=" << epct(0.99) << "us"
                          << " exec_max=" << s_exec_max << "us"
                          << " batch_max=" << s_batch_max;
          s_q_samples.clear();
          s_exec_samples.clear();
          s_win_start = exec_end;
          s_q_over5ms = s_q_over20ms = 0;
          s_q_max = s_exec_max = 0;
          s_batch_max = 0;
        }
      }
    }
  }

  /**
   * @brief Called on the control stream thread to queue an input message.
   * @param input The input context pointer.
   * @param input_data The input message.
   * @param via_fallback 控制連線不通、改從備援（QUIC 的輸入 flow）來的。
   */
  void passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data, bool via_fallback) {
    // §REVIEW-1111：後面依 magic 直接把緩衝區當成各種封包結構來讀（批次合併還會寫），卻沒有對過實際長度。
    // 空的或不到一個標頭的丟掉（空 vector 的 data() 是空指標，解參考就整個服務結束）；比最大的結構短的補零到
    // k_min_input_packet——不拒收，舊 client 送的較短封包照樣能用，只是讀不到別人的記憶體。
    constexpr std::size_t k_min_input_packet = 128;
    static_assert(k_min_input_packet >= sizeof(SS_SC_HID_FEATURE_PACKET) && k_min_input_packet >= sizeof(NV_MULTI_CONTROLLER_PACKET) &&
                  k_min_input_packet >= sizeof(SS_PEN_PACKET) && k_min_input_packet >= sizeof(SS_TOUCH_PACKET) &&
                  k_min_input_packet >= sizeof(NV_UNICODE_PACKET) && k_min_input_packet >= sizeof(SS_CONTROLLER_MOTION_PACKET));
    if (input_data.size() < sizeof(NV_INPUT_HEADER)) {
      BOOST_LOG(debug) << "Dropping input packet shorter than its header ("sv << input_data.size() << " bytes)"sv;
      return;
    }
    if (input_data.size() < k_min_input_packet) {
      input_data.resize(k_min_input_packet, 0);
    }
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      // §REVIEW-1111：佇列沒有上限。輸入執行緒卡住（SendInput 被擋、虛擬手把逾時）時 client 還在一直送，
      // 每則都留一份、再排一個工作，記憶體一路長。正常情況佇列是個位數；積到這麼多的輸入早就過時了，丟掉新的。
      constexpr std::size_t k_max_queued_inputs = 2048;
      if (input->input_queue.size() >= k_max_queued_inputs) {
        static std::atomic<int> dropped {0};
        if ((dropped.fetch_add(1) % 1000) == 0) {
          BOOST_LOG(warning) << "Input queue is full ("sv << k_max_queued_inputs << " pending); dropping input"sv;
        }
        return;
      }
      input->input_queue.push_back({std::move(input_data), std::chrono::steady_clock::now(),
                                    via_fallback ? held_inputs::path_e::fallback : held_inputs::path_e::control});
    }
    task_pool.push(passthrough_next_message, input);
  }

  void release_lost_inputs(std::shared_ptr<input_t> &input) {
    {
      // 標記排進同一條佇列：client 重連後會把斷線期間沒送出去的輸入補送過來（例如剛按下的 D），要先放開舊的、再處理那些。
      // 另外排一個工作做不到這個順序——輸入執行緒一次會把佇列裡的全部取走。佇列滿了也要收這一筆
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->input_queue.push_back({{}, std::chrono::steady_clock::now(), held_inputs::path_e::control});
    }
    task_pool.push(passthrough_next_message, input);
  }

  void reset(std::shared_ptr<input_t> &input) {
    task_pool.cancel(key_press_repeat_id);
    task_pool.cancel(input->mouse_left_button_timeout);
    input->mouse_left_button_timeout = nullptr;

    // 左鍵在絕對座標下會延 10ms 才注入放開，而且 mouse_press 在排程當下就清成 0。
    // 斷線若剛好落在這 10ms，取消延遲之後舊的迴圈看不到還按著的鍵。
    // 平台自己記實際注入過的鍵，這裡一律請它放開，並等輸入執行緒做完再拆觸控裝置。
    // join() 不在輸入執行緒上，等這次工作不會把自己卡住。
    // §REVIEW-1203 #36：task_pool 是單執行緒，hang 看門狗（force_kill）也排在同一個池上；池被長工作卡住時
    // 不能無限等，否則場次收尾停住、看門狗也救不了。最多等 2 秒，逾時記 log 照樣收尾。工作持有 input 的
    // shared_ptr，觸控裝置（client_context）會在放開之後、最後一個參照放掉時才拆，沒等到也安全。
    auto fut = task_pool.push([input]() {
      platf::release_all_buttons(platf_input);
      platf::release_client_buttons(input->client_context.get());
      for (auto &pressed : mouse_press) {
        pressed = 0;
      }
      sync_mouse_down_mask(*input);  // §CLIENT-CURSOR（Linux／KMS 量測）
      for (auto &kp : key_press) {
        kp.second = false;
      }
    });
    if (fut.wait_for(2s) != std::future_status::ready) {
      BOOST_LOG(warning) << "[VIPLE-INPUT] reset: input thread busy for 2 s, not waiting for the button release"sv;
    }
  }

  class deinit_t: public platf::deinit_t {
  public:
    ~deinit_t() override {
      platf_input.reset();
    }
  };

  [[nodiscard]] std::unique_ptr<platf::deinit_t> init() {
    platf_input = platf::input();
#ifdef _WIN32
    {
      // §SC-HID-GATE：沒有場次時虛擬 Steam Controller 一律停用（說明在 VipleSCHid.h 的 VipleSCHidSetEnabled）
      const int rc = VipleSCHidSetEnabled(0);
      BOOST_LOG(info) << "[SC-HID] startup: virtual Steam Controller disabled until a client brings a real one (result=" << rc
                      << "; 1=disabled 2=already disabled 0=failed -1=driver not installed)";
    }
#endif

    return std::make_unique<deinit_t>();
  }

  bool probe_gamepads() {
    auto input = static_cast<platf::input_t *>(platf_input.get());
    const auto gamepads = platf::supported_gamepads(input);
    for (auto &gamepad : gamepads) {
      if (gamepad.is_enabled && gamepad.name != "auto") {
        return false;
      }
    }
    return true;
  }

  int vr_pad_alloc(const std::shared_ptr<input_t> &input) {
    if (!input) {
      return -1;
    }
    // §REVIEW-1224 S2-5：手把輸入關掉時也不給 VR 場次建虛擬手把；呼叫端當成配置失敗，留在 VR 手把
    if (!config::input.controller) {
      BOOST_LOG(info) << "[VIPLE-VR-PADMODE] controller input is disabled in the settings; no virtual Xbox pad"sv;
      return -1;
    }
    // 在 task pool 執行緒上建立並等結果（一般手把的 alloc／update／free 都在這條執行緒，避免與它們並行碰 ViGEm 的陣列）
    // §REVIEW-1111：分成兩段任務，中間的 200 ms 用延遲任務排，不在這條執行緒上睡——它是唯一的輸入執行緒，睡著的時候
    // 滑鼠、鍵盤、其他手把全部停住。另外：呼叫端等 2 秒逾時後任務其實還會跑完，建出來的手把沒有人擁有（padmode 以為失敗、
    // 不更新也不釋放，還佔著 XInput 第 0 格）；配置失敗時被拔掉的 client 手把也沒有插回去。現在用共用狀態處理這兩種情況。
    struct pad_alloc_state_t {
      std::promise<int> result;
      std::mutex mtx;  // 保護「看 abandoned＋交出結果」與「設 abandoned＋看結果到了沒」這兩段，避免兩邊剛好錯過
      bool abandoned = false;
      bool delivered = false;
      std::vector<size_t> parked;  // 這一次拔掉的 client 手把（只在 task pool 執行緒上讀寫）
    };
    auto st = std::make_shared<pad_alloc_state_t>();
    auto fut = st->result.get_future();

    // 第二段：插上虛擬手把；失敗或呼叫端已經放棄時把剛才拔掉的插回去
    auto finish = [input, st]() {
      const auto replug = [&]() {
        for (const auto i : st->parked) {
          auto &g = input->gamepads[i];
          if (!g.parked || g.id >= 0) {
            continue;
          }
          const int rid = alloc_id(gamepadMask);
          if (rid < 0) {
            continue;
          }
          if (platf::alloc_gamepad(platf_input, {rid, (uint8_t) i}, g.arrival, input->feedback_queue)) {
            free_id(gamepadMask, rid);
            continue;
          }
          g.id = rid;
          g.parked = false;
        }
      };
      int id = alloc_id(gamepadMask);
      if (id >= 0) {
        platf::gamepad_arrival_t arrival {LI_CTYPE_XBOX, 0, 0};
        if (platf::alloc_gamepad(platf_input, {id, VR_PAD_CONTROLLER_NUMBER}, arrival, input->feedback_queue)) {
          free_id(gamepadMask, id);
          id = -1;
        }
      }
      std::lock_guard lk(st->mtx);
      if (id >= 0 && st->abandoned) {
        BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] virtual pad " << id << " was ready after the caller gave up - removing it"sv;
        free_gamepad(platf_input, id);
        id = -1;
      }
      if (id < 0) {
        replug();
      }
      st->delivered = true;
      st->result.set_value(id);
    };

    task_pool.push([input, st, finish]() {
      // §VR-PADMODE-SLOT：先拔掉從沒送過輸入的 client 手把，讓 padmode 的手把拿到 XInput 第 0 格
      for (size_t i = 0; i < input->gamepads.size(); ++i) {
        auto &g = input->gamepads[i];
        if (g.id < 0 || g.seen_input) {
          continue;
        }
        if (g.back_timeout_id) {
          task_pool.cancel(g.back_timeout_id);
          g.back_timeout_id = nullptr;
        }
        BOOST_LOG(info) << "[VIPLE-VR-PADMODE] client gamepad " << i << " (pad=" << g.id
                        << ") never sent input, unplugged so the VR pad gets the first slot";
        free_gamepad(platf_input, g.id);
        g.id = -1;
        g.parked = true;
        g.gamepad_state = {};
        g.back_button_state = button_state_e::NONE;
        g.home_held = false;
        st->parked.push_back(i);
      }
      if (st->parked.empty()) {
        finish();
      } else {
        task_pool.pushDelayed(finish, 200ms);  // 等 XInput 收回那一格再插新的
      }
    });
    if (fut.wait_for(2s) != std::future_status::ready) {
      BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] task pool busy, virtual pad allocation timed out"sv;
      std::lock_guard lk(st->mtx);
      if (!st->delivered) {
        st->abandoned = true;  // 任務之後看到這個旗標會自己把手把收掉
        return -1;
      }
      // 剛好在逾時的同時完成：結果照用
    }
    return fut.get();
  }

  namespace {
    // §REVIEW-1111：每支虛擬手把「還沒送出去的最新狀態」。有這一筆＝已經有一個工作排在輸入執行緒上等著送。
    std::mutex vr_pad_latest_mtx;
    std::unordered_map<int, platf::gamepad_state_t> vr_pad_latest;
  }  // namespace

  void vr_pad_update(int id, const platf::gamepad_state_t &state) {
    if (id < 0) {
      return;
    }
    // §REVIEW-1111：追蹤是顯示更新率的 4 倍（144 Hz 就是每秒 576 筆），搖桿或方向盤一動幾乎每筆都不同。
    // 原本每筆都排一個工作：輸入執行緒一落後，佇列裡每一筆舊狀態都還是會依序打進 ViGEm，把停頓再拉長。
    // 現在已經有工作在排隊時只換掉內容，工作跑的時候送當下最新的那一筆（順序仍在之後的 pad_free 之前）。
    {
      std::lock_guard lk {vr_pad_latest_mtx};
      const bool queued = vr_pad_latest.find(id) != vr_pad_latest.end();
      vr_pad_latest[id] = state;
      if (queued) {
        return;
      }
    }
    task_pool.push([id]() {
      platf::gamepad_state_t latest;
      {
        std::lock_guard lk {vr_pad_latest_mtx};
        const auto it = vr_pad_latest.find(id);
        if (it == vr_pad_latest.end()) {
          return;
        }
        latest = it->second;
        vr_pad_latest.erase(it);
      }
      platf::gamepad_update(platf_input, id, latest);
    });
  }

  void vr_pad_free(int id) {
    if (id < 0) {
      return;
    }
    task_pool.push([id]() {
      free_gamepad(platf_input, id);
    });
  }

  std::shared_ptr<input_t> alloc(safe::mail_t mail) {
    auto input = std::make_shared<input_t>(
      mail->event<input::touch_port_t>(mail::touch_port),
      mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback)
    );

#ifdef _WIN32
    // §SC-HID eager-poll 2026-07-02：輪詢執行緒改為 session 建立即啟動。
    // 舊設計「第一個 SC input 封包才啟動」在實體控制器閒置入睡（不吐
    // 0x45）時形成死鎖：Steam 的 GetControllerInfo 沒人轉發、input 又
    // 因為沒人按而永遠不來。feature 請求是 host 主動發起的（睡眠中的
    // 實體 SC 仍會回 feature 查詢），不該被 input 流量閘住。
    // 無控制器的 session 只多一條 20ms 輪詢執行緒（裝置缺席時有退避）。
    // §REVIEW-1224 S2-5：手把輸入關掉時虛擬裝置不會用到，不必開
    if (config::input.controller) {
      start_sc_hid_poll_thread(input);
    }
#endif

    // §INPUT-OFF：設定關掉的輸入，封包照收、照計數，但不執行。不記這一行的話，看 log 會以為是送到了卻沒反應
    if (!config::input.mouse || !config::input.keyboard || !config::input.controller) {
      BOOST_LOG(info) << "[VIPLE-INPUT] turned off in the settings, so ignored in this session:"sv
                      << (config::input.mouse ? ""sv : " mouse, touch and pen;"sv)
                      << (config::input.keyboard ? ""sv : " keyboard;"sv)
                      << (config::input.controller ? ""sv : " gamepad;"sv);
    }

    // Workaround to ensure new frames will be captured when a client connects
    task_pool.pushDelayed([]() {
      platf::move_mouse(platf_input, 1, 1);
      platf::move_mouse(platf_input, -1, -1);
    },
                          100ms);

    return input;
  }
}  // namespace input

namespace platf {
  // §CLIENT-CURSOR（Linux／KMS 熱點量測）：實作在 input.cpp，因為只有這裡知道輸入佇列、touch_port 與「被拉回去」觀察者。
  // 登記在 set_client_cursor_absolute_observer（協商成功的場次才會被呼叫）。
  bool linux_cursor_probe_send_abs(int x, int y) {
    auto input = input::linux_cursor_probe_input.lock();
    if (!input) {
      return false;
    }
    // 先同步確認 touch_port 已到位（同 host_point_to_stream_position 從控制執行緒讀的作法），送不出去就回 false，
    // 量測端據此不開始、不判定熱點 (0,0)。實際注入排進輸入執行緒（task_pool），與一般輸入同一順序、不碰觀察者。
    const auto tp = input::refreshed_touch_port(input);
    if (!tp || tp.env_width <= 0 || tp.env_height <= 0) {
      return false;
    }
    task_pool.push([input, x, y]() mutable {
      const auto current = input::copy_touch_port(input);
      if (!current || current.env_width <= 0 || current.env_height <= 0) {
        return;
      }
      // 與 passthrough 的絕對座標同一組 abs_port：座標是桌面像素，寬高用環境邏輯尺寸（有縮放時）否則物理尺寸。
      const touch_port_t abs_port {
        current.offset_x,
        current.offset_y,
        (current.env_logical_width != 0 && current.env_logical_height != 0) ? current.env_logical_width : current.env_width,
        (current.env_logical_width != 0 && current.env_logical_height != 0) ? current.env_logical_height : current.env_height
      };
      abs_mouse(input::platf_input, abs_port, static_cast<float>(x), static_cast<float>(y));
    });
    return true;
  }

  bool linux_cursor_probe_any_button_down() {
    const auto input = input::linux_cursor_probe_input.lock();
    if (!input) {
      return true;  // 沒有登記：保守當成有按鍵，不量測
    }
    return input->mouse_down_mask.load(std::memory_order_relaxed) != 0;
  }

  bool linux_cursor_probe_last_mouse_ms(std::uint64_t &out_ms) {
    const auto input = input::linux_cursor_probe_input.lock();
    if (!input) {
      return false;
    }
    const auto v = input->last_mouse_input_ms.load(std::memory_order_relaxed);
    if (v == 0) {
      return false;
    }
    out_ms = v;
    return true;
  }
}  // namespace platf
