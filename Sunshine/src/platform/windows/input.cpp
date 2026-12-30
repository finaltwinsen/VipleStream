/**
 * @file src/platform/windows/input.cpp
 * @brief Definitions for input handling on Windows.
 */
// Must be defined before any header includes math.h/cmath to expose M_PI on MSVC
#define _USE_MATH_DEFINES
#define WINVER 0x0A00

// platform includes
#include <chrono>
#include <Windows.h>

// standard includes
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

// lib includes
#include <ViGEm/Client.h>

// local includes
#include "keylayout.h"
#include "misc.h"
#include "src/client_cursor.h"  // §CLIENT-CURSOR
#include "src/config.h"
#include "src/cursor_visibility.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/thread_scratch.h"
#include "ime_state.h"
#include "stream_menu.h"

namespace platf {
  using namespace std::literals;

  // §REVIEW-1103：原本存 HDESK，但 syncThreadDesktop 回傳前已 CloseDesktop，數值會被重用；改存桌面名稱。
  // §TLS-EXIT（2026-12-09）：原本是 thread_local std::wstring（會在使用到的函式各註冊一次 __cxa_thread_atexit），
  // MinGW 上執行緒結束時 use-after-free，改用 util::thread_scratch（見 src/thread_scratch.h）。
  struct last_known_desktop_tag;
  inline std::wstring &last_known_input_desktop() {
    return util::thread_scratch<std::wstring, last_known_desktop_tag>();
  }

  constexpr touch_port_t target_touch_port {
    0,
    0,
    65535,
    65535
  };

  using client_t = util::safe_ptr<_VIGEM_CLIENT_T, vigem_free>;
  using target_t = util::safe_ptr<_VIGEM_TARGET_T, vigem_target_free>;

  void CALLBACK x360_notify(
    client_t::pointer client,
    target_t::pointer target,
    std::uint8_t largeMotor,
    std::uint8_t smallMotor,
    std::uint8_t /* led_number */,
    void *userdata
  );

  void CALLBACK ds4_notify(
    client_t::pointer client,
    target_t::pointer target,
    std::uint8_t largeMotor,
    std::uint8_t smallMotor,
    DS4_LIGHTBAR_COLOR /* led_color */,
    void *userdata
  );

  struct gp_touch_context_t {
    uint8_t pointerIndex;
    uint16_t x;
    uint16_t y;
  };

  class vigem_t;

  // §REVIEW-1215 R013：回呼改帶穩定的 gamepad index 與世代編號，不再把裸 target 指標排進 task_pool，
  // 避免 target 釋放後被新 target 重用，讓舊震動／燈光回呼誤配到新的手把。
  struct gamepad_notify_context_t {
    vigem_t *owner = nullptr;
    int index = -1;
    std::uint64_t generation = 0;
  };

  struct gamepad_context_t {
    target_t gp;
    feedback_queue_t feedback_queue;

    union {
      XUSB_REPORT x360;
      DS4_REPORT_EX ds4;
    } report;

    // Map from pointer ID to pointer index
    std::map<uint32_t, uint8_t> pointer_id_map;
    uint8_t available_pointers;

    uint8_t client_relative_index;

    thread_pool_util::ThreadPool::task_id_t repeat_task {};
    std::chrono::steady_clock::time_point last_report_ts;

    gamepad_feedback_msg_t last_rumble;
    gamepad_feedback_msg_t last_rgb_led;

    // §REVIEW-1215 R013：每次配置遞增，用來辨識過期的通知回呼
    std::uint64_t generation = 0;
    gamepad_notify_context_t notify_context;
  };

  constexpr float EARTH_G = 9.80665f;

#define MPS2_TO_DS4_ACCEL(x) (int32_t) (((x) / EARTH_G) * 8192)
#define DPS_TO_DS4_GYRO(x) (int32_t) ((x) * (1024 / 64))

#define APPLY_CALIBRATION(val, bias, scale) (int32_t) (((float) (val) + (bias)) / (scale))

  constexpr DS4_TOUCH ds4_touch_unused = {
    .bPacketCounter = 0,
    .bIsUpTrackingNum1 = 0x80,
    .bTouchData1 = {0x00, 0x00, 0x00},
    .bIsUpTrackingNum2 = 0x80,
    .bTouchData2 = {0x00, 0x00, 0x00},
  };

  // See https://github.com/ViGEm/ViGEmBus/blob/22835473d17fbf0c4d4bb2f2d42fd692b6e44df4/sys/Ds4Pdo.cpp#L153-L164
  constexpr DS4_REPORT_EX ds4_report_init_ex = {
    {{.bThumbLX = 0x80,
      .bThumbLY = 0x80,
      .bThumbRX = 0x80,
      .bThumbRY = 0x80,
      .wButtons = DS4_BUTTON_DPAD_NONE,
      .bSpecial = 0,
      .bTriggerL = 0,
      .bTriggerR = 0,
      .wTimestamp = 0,
      .bBatteryLvl = 0xFF,
      .wGyroX = 0,
      .wGyroY = 0,
      .wGyroZ = 0,
      .wAccelX = 0,
      .wAccelY = 0,
      .wAccelZ = 0,
      ._bUnknown1 = {0x00, 0x00, 0x00, 0x00, 0x00},
      .bBatteryLvlSpecial = 0x1A,  // Wired - Full battery
      ._bUnknown2 = {0x00, 0x00},
      .bTouchPacketsN = 1,
      .sCurrentTouch = ds4_touch_unused,
      .sPreviousTouch = {ds4_touch_unused, ds4_touch_unused}}}
  };

  /**
   * @brief Updates the DS4 input report with the provided motion data.
   * @details Acceleration is in m/s^2 and gyro is in deg/s.
   * @param gamepad The gamepad to update.
   * @param motion_type The type of motion data.
   * @param x X component of motion.
   * @param y Y component of motion.
   * @param z Z component of motion.
   */
  static void ds4_update_motion(gamepad_context_t &gamepad, uint8_t motion_type, float x, float y, float z) {
    auto &report = gamepad.report.ds4.Report;

    // Use int32 to process this data, so we can clamp if needed.
    int32_t intX;
    int32_t intY;
    int32_t intZ;

    switch (motion_type) {
      case LI_MOTION_TYPE_ACCEL:
        // Convert to the DS4's accelerometer scale
        intX = MPS2_TO_DS4_ACCEL(x);
        intY = MPS2_TO_DS4_ACCEL(y);
        intZ = MPS2_TO_DS4_ACCEL(z);

        // Apply the inverse of ViGEmBus's calibration data
        intX = APPLY_CALIBRATION(intX, -297, 1.010796f);
        intY = APPLY_CALIBRATION(intY, -42, 1.014614f);
        intZ = APPLY_CALIBRATION(intZ, -512, 1.024768f);
        break;
      case LI_MOTION_TYPE_GYRO:
        // Convert to the DS4's gyro scale
        intX = DPS_TO_DS4_GYRO(x);
        intY = DPS_TO_DS4_GYRO(y);
        intZ = DPS_TO_DS4_GYRO(z);

        // Apply the inverse of ViGEmBus's calibration data
        intX = APPLY_CALIBRATION(intX, 1, 0.977596f);
        intY = APPLY_CALIBRATION(intY, 0, 0.972370f);
        intZ = APPLY_CALIBRATION(intZ, 0, 0.971550f);
        break;
      default:
        return;
    }

    // Clamp the values to the range of the data type
    intX = std::clamp(intX, (int32_t) INT16_MIN, (int32_t) INT16_MAX);
    intY = std::clamp(intY, (int32_t) INT16_MIN, (int32_t) INT16_MAX);
    intZ = std::clamp(intZ, (int32_t) INT16_MIN, (int32_t) INT16_MAX);

    // Populate the report
    switch (motion_type) {
      case LI_MOTION_TYPE_ACCEL:
        report.wAccelX = (int16_t) intX;
        report.wAccelY = (int16_t) intY;
        report.wAccelZ = (int16_t) intZ;
        break;
      case LI_MOTION_TYPE_GYRO:
        report.wGyroX = (int16_t) intX;
        report.wGyroY = (int16_t) intY;
        report.wGyroZ = (int16_t) intZ;
        break;
      default:
        return;
    }
  }

  class vigem_t {
  public:
    int init() {
      // Probe ViGEm during startup to see if we can successfully attach gamepads. This will allow us to
      // immediately display the error message in the web UI even before the user tries to stream.
      client_t client {vigem_alloc()};
      VIGEM_ERROR status = vigem_connect(client.get());
      if (!VIGEM_SUCCESS(status)) {
        // Log a special fatal message for this case to show the error in the web UI
        BOOST_LOG(fatal) << "ViGEmBus is not installed or running. You must install ViGEmBus for gamepad support!"sv;
      } else {
        vigem_disconnect(client.get());
      }

      gamepads.resize(MAX_GAMEPADS);
      for (int i = 0; i < (int) gamepads.size(); ++i) {
        gamepads[i].notify_context.owner = this;
        gamepads[i].notify_context.index = i;
      }

      return 0;
    }

    /**
     * @brief Attaches a new gamepad.
     * @param id The gamepad ID.
     * @param feedback_queue The queue for posting messages back to the client.
     * @param gp_type The type of gamepad.
     * @return 0 on success.
     */
    int alloc_gamepad_internal(const gamepad_id_t &id, feedback_queue_t &feedback_queue, VIGEM_TARGET_TYPE gp_type) {
      if (id.globalIndex >= gamepads.size()) {
        BOOST_LOG(error) << "Gamepad index out of bounds: "sv << id.globalIndex;
        return -1;
      }
      auto &gamepad = gamepads[id.globalIndex];
      assert(!gamepad.gp);

      gamepad.generation = next_generation++;
      if (next_generation == 0) {
        next_generation = 1;
      }
      gamepad.notify_context.owner = this;
      gamepad.notify_context.index = static_cast<int>(id.globalIndex);
      gamepad.notify_context.generation = gamepad.generation;

      gamepad.client_relative_index = id.clientRelativeIndex;
      gamepad.last_report_ts = std::chrono::steady_clock::now();

      // Establish a connect to the ViGEm driver if we don't have one yet
      if (!client) {
        BOOST_LOG(debug) << "Connecting to ViGEmBus driver"sv;
        client.reset(vigem_alloc());

        auto status = vigem_connect(client.get());
        if (!VIGEM_SUCCESS(status)) {
          BOOST_LOG(warning) << "Couldn't setup connection to ViGEm for gamepad support ["sv << util::hex(status).to_string_view() << ']';
          client.reset();
          return -1;
        }
      }

      if (gp_type == Xbox360Wired) {
        gamepad.gp.reset(vigem_target_x360_alloc());
        XUSB_REPORT_INIT(&gamepad.report.x360);
      } else {
        gamepad.gp.reset(vigem_target_ds4_alloc());

        // There is no equivalent DS4_REPORT_EX_INIT()
        gamepad.report.ds4 = ds4_report_init_ex;

        // Set initial accelerometer and gyro state
        ds4_update_motion(gamepad, LI_MOTION_TYPE_ACCEL, 0.0f, EARTH_G, 0.0f);
        ds4_update_motion(gamepad, LI_MOTION_TYPE_GYRO, 0.0f, 0.0f, 0.0f);

        // Request motion events from the client at 100 Hz
        feedback_queue->raise(gamepad_feedback_msg_t::make_motion_event_state(gamepad.client_relative_index, LI_MOTION_TYPE_ACCEL, 100));
        feedback_queue->raise(gamepad_feedback_msg_t::make_motion_event_state(gamepad.client_relative_index, LI_MOTION_TYPE_GYRO, 100));

        // We support pointer index 0 and 1
        // §REVIEW-1215 R013：配置新手把時清掉上一場留下的 pointer 映射，讓 map 與 available_pointers 一致
        gamepad.pointer_id_map.clear();
        gamepad.available_pointers = 0x3;
      }

      auto status = vigem_target_add(client.get(), gamepad.gp.get());
      if (!VIGEM_SUCCESS(status)) {
        BOOST_LOG(error) << "Couldn't add Gamepad to ViGEm connection ["sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      gamepad.feedback_queue = std::move(feedback_queue);

      if (gp_type == Xbox360Wired) {
        status = vigem_target_x360_register_notification(client.get(), gamepad.gp.get(), x360_notify, &gamepad.notify_context);
      } else {
        status = vigem_target_ds4_register_notification(client.get(), gamepad.gp.get(), ds4_notify, &gamepad.notify_context);
      }

      if (!VIGEM_SUCCESS(status)) {
        BOOST_LOG(warning) << "Couldn't register notifications for rumble support ["sv << util::hex(status).to_string_view() << ']';
      }

      return 0;
    }

    /**
     * @brief 取消已註冊的通知回呼。
     * @details §REVIEW-1215 R013：已知 ViGEmClient 的通知執行緒是 detach 的、沒有等待介面，target 釋放後執行緒仍可能
     *          讀到已釋放的 _Target->Notification；不修原因：需要修改範圍外的 third-party/ViGEmClient 原始碼（列跨域）。
     *          這裡先在 remove/free 前取消通知（DS4 的 unregister 實作直接轉呼叫 x360 同一個 handler），並以 index／世代
     *          過濾舊回呼，避免誤配到新配置的手把。
     */
    void unregister_notification(gamepad_context_t &gamepad) {
      if (gamepad.gp) {
        vigem_target_x360_unregister_notification(gamepad.gp.get());
      }
    }

    /**
     * @brief 拔掉之前先送一筆全鬆開。ViGEm 移除目標不會補鍵。
     */
    void neutralize_gamepad(gamepad_context_t &gamepad) {
      if (gamepad.repeat_task) {
        task_pool.cancel(gamepad.repeat_task);
        gamepad.repeat_task = nullptr;
      }
      // §REVIEW-1215 R013：拔掉／中斷時清空觸控板 pointer 映射，避免下一次配置沿用舊槽位
      gamepad.pointer_id_map.clear();
      gamepad.available_pointers = 0x3;
      if (!client || !gamepad.gp || !vigem_target_is_attached(gamepad.gp.get())) {
        return;
      }

      if (vigem_target_get_type(gamepad.gp.get()) == Xbox360Wired) {
        XUSB_REPORT_INIT(&gamepad.report.x360);
        auto status = vigem_target_x360_update(client.get(), gamepad.gp.get(), gamepad.report.x360);
        if (!VIGEM_SUCCESS(status)) {
          BOOST_LOG(warning) << "[VIPLE-INPUT] ViGEm neutral X360 failed ["sv << util::hex(status).to_string_view() << ']';
        }
      } else {
        gamepad.report.ds4 = ds4_report_init_ex;
        auto status = vigem_target_ds4_update_ex(client.get(), gamepad.gp.get(), gamepad.report.ds4);
        if (!VIGEM_SUCCESS(status)) {
          BOOST_LOG(warning) << "[VIPLE-INPUT] ViGEm neutral DS4 failed ["sv << util::hex(status).to_string_view() << ']';
        }
      }
    }

    /**
     * @brief Detaches the specified gamepad
     * @param nr The gamepad.
     */
    void free_target(int nr) {
      if (nr < 0 || (size_t) nr >= gamepads.size()) {
        return;
      }
      auto &gamepad = gamepads[nr];

      if (gamepad.repeat_task) {
        task_pool.cancel(gamepad.repeat_task);
        gamepad.repeat_task = nullptr;
      }

      if (gamepad.gp && vigem_target_is_attached(gamepad.gp.get())) {
        neutralize_gamepad(gamepad);
        // §REVIEW-1215 R013：先取消通知再移除／釋放 target，縮小通知執行緒碰到已釋放 target 的窗口
        unregister_notification(gamepad);
        auto status = vigem_target_remove(client.get(), gamepad.gp.get());
        if (!VIGEM_SUCCESS(status)) {
          BOOST_LOG(warning) << "Couldn't detach gamepad from ViGEm ["sv << util::hex(status).to_string_view() << ']';
        }
      } else if (gamepad.gp) {
        unregister_notification(gamepad);
      }

      gamepad.gp.reset();
      gamepad.generation = 0;
      gamepad.notify_context.generation = 0;

      // Disconnect from ViGEm if we just removed the last gamepad
      bool disconnect = true;
      for (auto &gamepad : gamepads) {
        if (gamepad.gp && vigem_target_is_attached(gamepad.gp.get())) {
          disconnect = false;
          break;
        }
      }
      if (disconnect) {
        BOOST_LOG(debug) << "Disconnecting from ViGEmBus driver"sv;
        vigem_disconnect(client.get());
        client.reset();
      }
    }

    /**
     * @brief Pass rumble data back to the client.
     * @param index The gamepad index.
     * @param generation The gamepad generation.
     * @param largeMotor The large motor.
     * @param smallMotor The small motor.
     */
    void rumble(int index, std::uint64_t generation, std::uint8_t largeMotor, std::uint8_t smallMotor) {
      if (index < 0 || static_cast<size_t>(index) >= gamepads.size()) {
        return;
      }
      auto &gamepad = gamepads[index];
      // §REVIEW-1215 R013：世代不合＝舊 target 的回呼，直接丟棄，不可套到現在這個手把
      if (!gamepad.gp || gamepad.generation != generation) {
        return;
      }

      // Convert from 8-bit to 16-bit values
      uint16_t normalizedLargeMotor = largeMotor << 8;
      uint16_t normalizedSmallMotor = smallMotor << 8;

      // Don't resend duplicate rumble data
      if (normalizedSmallMotor != gamepad.last_rumble.data.rumble.highfreq ||
          normalizedLargeMotor != gamepad.last_rumble.data.rumble.lowfreq) {
        // We have to use the client-relative index when communicating back to the client
        gamepad_feedback_msg_t msg = gamepad_feedback_msg_t::make_rumble(
          gamepad.client_relative_index,
          normalizedLargeMotor,
          normalizedSmallMotor
        );
        gamepad.feedback_queue->raise(msg);
        gamepad.last_rumble = msg;
      }
    }

    /**
     * @brief Pass RGB LED data back to the client.
     * @param index The gamepad index.
     * @param generation The gamepad generation.
     * @param r The red channel.
     * @param g The red channel.
     * @param b The red channel.
     */
    void set_rgb_led(int index, std::uint64_t generation, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
      if (index < 0 || static_cast<size_t>(index) >= gamepads.size()) {
        return;
      }
      auto &gamepad = gamepads[index];
      // §REVIEW-1215 R013：世代不合＝舊 target 的回呼，直接丟棄
      if (!gamepad.gp || gamepad.generation != generation) {
        return;
      }

      // Don't resend duplicate RGB data
      if (r != gamepad.last_rgb_led.data.rgb_led.r ||
          g != gamepad.last_rgb_led.data.rgb_led.g ||
          b != gamepad.last_rgb_led.data.rgb_led.b) {
        // We have to use the client-relative index when communicating back to the client
        gamepad_feedback_msg_t msg = gamepad_feedback_msg_t::make_rgb_led(gamepad.client_relative_index, r, g, b);
        gamepad.feedback_queue->raise(msg);
        gamepad.last_rgb_led = msg;
      }
    }

    /**
     * @brief vigem_t destructor.
     */
    ~vigem_t() {
      if (client) {
        for (auto &gamepad : gamepads) {
          if (gamepad.gp) {
            // §REVIEW-1215 R013：釋放前先取消通知
            unregister_notification(gamepad);
          }
          if (gamepad.gp && vigem_target_is_attached(gamepad.gp.get())) {
            neutralize_gamepad(gamepad);
            auto status = vigem_target_remove(client.get(), gamepad.gp.get());
            if (!VIGEM_SUCCESS(status)) {
              BOOST_LOG(warning) << "Couldn't detach gamepad from ViGEm ["sv << util::hex(status).to_string_view() << ']';
            }
          }
          gamepad.generation = 0;
          gamepad.notify_context.generation = 0;
        }

        vigem_disconnect(client.get());
      }
    }

    std::vector<gamepad_context_t> gamepads;

    client_t client;
    std::uint64_t next_generation = 1;
  };

  void CALLBACK x360_notify(
    client_t::pointer client,
    target_t::pointer target,
    std::uint8_t largeMotor,
    std::uint8_t smallMotor,
    std::uint8_t /* led_number */,
    void *userdata
  ) {
    BOOST_LOG(debug)
      << "largeMotor: "sv << (int) largeMotor << std::endl
      << "smallMotor: "sv << (int) smallMotor;

    auto *ctx = static_cast<gamepad_notify_context_t *>(userdata);
    if (!ctx || !ctx->owner || ctx->generation == 0) {
      return;
    }
    task_pool.push(&vigem_t::rumble, ctx->owner, ctx->index, ctx->generation, largeMotor, smallMotor);
  }

  void CALLBACK ds4_notify(
    client_t::pointer client,
    target_t::pointer target,
    std::uint8_t largeMotor,
    std::uint8_t smallMotor,
    DS4_LIGHTBAR_COLOR led_color,
    void *userdata
  ) {
    BOOST_LOG(debug)
      << "largeMotor: "sv << (int) largeMotor << std::endl
      << "smallMotor: "sv << (int) smallMotor << std::endl
      << "LED: "sv << util::hex(led_color.Red).to_string_view() << ' '
      << util::hex(led_color.Green).to_string_view() << ' '
      << util::hex(led_color.Blue).to_string_view() << std::endl;

    auto *ctx = static_cast<gamepad_notify_context_t *>(userdata);
    if (!ctx || !ctx->owner || ctx->generation == 0) {
      return;
    }
    task_pool.push(&vigem_t::rumble, ctx->owner, ctx->index, ctx->generation, largeMotor, smallMotor);
    task_pool.push(&vigem_t::set_rgb_led, ctx->owner, ctx->index, ctx->generation, led_color.Red, led_color.Green, led_color.Blue);
  }

  struct input_raw_t {
    ~input_raw_t() {
      delete vigem;
    }

    vigem_t *vigem;

    // SendInput 是系統層的，只能放開這個行程真的注入過的鍵。
    bool mouse_down[6] {};
    std::unordered_set<std::uint32_t> keys_down;

    decltype(CreateSyntheticPointerDevice) *fnCreateSyntheticPointerDevice;
    decltype(InjectSyntheticPointerInput) *fnInjectSyntheticPointerInput;
    decltype(DestroySyntheticPointerDevice) *fnDestroySyntheticPointerDevice;
  };

  input_t input() {
    input_t result {new input_raw_t {}};
    auto &raw = *(input_raw_t *) result.get();

    raw.vigem = new vigem_t {};
    if (raw.vigem->init()) {
      delete raw.vigem;
      raw.vigem = nullptr;
    }

    // Get pointers to virtual touch/pen input functions (Win10 1809+)
    raw.fnCreateSyntheticPointerDevice = (decltype(CreateSyntheticPointerDevice) *) GetProcAddress(GetModuleHandleA("user32.dll"), "CreateSyntheticPointerDevice");
    raw.fnInjectSyntheticPointerInput = (decltype(InjectSyntheticPointerInput) *) GetProcAddress(GetModuleHandleA("user32.dll"), "InjectSyntheticPointerInput");
    raw.fnDestroySyntheticPointerDevice = (decltype(DestroySyntheticPointerDevice) *) GetProcAddress(GetModuleHandleA("user32.dll"), "DestroySyntheticPointerDevice");

    return result;
  }

  /**
   * @brief Calls SendInput() and switches input desktops if required.
   * @param i The `INPUT` struct to send.
   */
  void send_input(INPUT &i) {
    // §INPUT-SENDINPUT 診斷（2026-09-21 鍵鼠斷續事故）：SendInput 會同步呼叫其他
    // 行程的 WH_KEYBOARD_LL / WH_MOUSE_LL hook（例如 host 上的 Steam），hook 宿主執行緒
    // 忙碌時本呼叫最長卡到 LowLevelHooksTimeout；task_pool 只有一條執行緒，之後所有
    // 鍵鼠封包都跟著排隊。量一下就知道停頓是不是發生在這一步。
    auto t0 = std::chrono::steady_clock::now();
    int retries = 0;
  retry:
    auto send = SendInput(1, &i, sizeof(INPUT));
    const auto t1 = std::chrono::steady_clock::now();
    {
      const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
      const auto ms = us / 1000;
      if (ms >= 20) {
        static std::chrono::steady_clock::time_point s_lastLog {};
        static uint32_t s_suppressed = 0;
        if (t1 - s_lastLog >= std::chrono::milliseconds(200)) {
          BOOST_LOG(info) << "[VIPLE-INPUT-SENDINPUT-SLOW] SendInput took " << ms << " ms (type="
                          << (i.type == INPUT_MOUSE ? "mouse" : i.type == INPUT_KEYBOARD ? "keyboard" : "other")
                          << ", suppressed since last=" << s_suppressed << ")";
          s_lastLog = t1;
          s_suppressed = 0;
        }
        else {
          s_suppressed++;
        }
      }

      static std::mutex s_lat_mtx;
      static std::vector<int64_t> s_samples;
      static std::chrono::steady_clock::time_point s_win_start {};
      static uint32_t s_over5ms = 0, s_over20ms = 0, s_over50ms = 0, s_retries_sum = 0;
      static int64_t s_max_us = 0;
      {
        std::lock_guard lk {s_lat_mtx};
        if (s_win_start == std::chrono::steady_clock::time_point {}) {
          s_win_start = t1;
          s_samples.reserve(4096);
        }
        if (s_samples.size() < 8192) {
          s_samples.push_back(us);
        }
        if (us > s_max_us) {
          s_max_us = us;
        }
        if (us >= 5000) {
          ++s_over5ms;
        }
        if (us >= 20000) {
          ++s_over20ms;
        }
        if (us >= 50000) {
          ++s_over50ms;
        }
        s_retries_sum += static_cast<uint32_t>(retries);
        if (t1 - s_win_start >= std::chrono::seconds(10) && !s_samples.empty()) {
          std::sort(s_samples.begin(), s_samples.end());
          const auto n = s_samples.size();
          const auto pct = [&](double p) -> int64_t {
            const auto idx = static_cast<size_t>((n - 1) * p);
            return s_samples[idx];
          };
          BOOST_LOG(info) << "[VIPLE-SENDINPUT-LAT10] n=" << n
                          << " p50=" << pct(0.50) << "us"
                          << " p95=" << pct(0.95) << "us"
                          << " p99=" << pct(0.99) << "us"
                          << " max=" << s_max_us << "us"
                          << " over5ms=" << s_over5ms
                          << " over20ms=" << s_over20ms
                          << " over50ms=" << s_over50ms
                          << " retries=" << s_retries_sum;
          s_samples.clear();
          s_win_start = t1;
          s_over5ms = s_over20ms = s_over50ms = s_retries_sum = 0;
          s_max_us = 0;
        }
      }
    }
    if (send != 1) {
      std::wstring desk_name;
      syncThreadDesktop(&desk_name);
      auto &last_desktop = last_known_input_desktop();
      if (last_desktop != desk_name && ++retries <= 2) {
        last_desktop = desk_name;
        goto retry;
      }
      BOOST_LOG(error) << "Couldn't send input"sv;
    }
  }

  /**
   * @brief Calls InjectSyntheticPointerInput() and switches input desktops if required.
   * @details Must only be called if InjectSyntheticPointerInput() is available.
   * @param input The global input context.
   * @param device The synthetic pointer device handle.
   * @param pointerInfo An array of `POINTER_TYPE_INFO` structs.
   * @param count The number of elements in `pointerInfo`.
   * @return true if input was successfully injected.
   */
  bool inject_synthetic_pointer_input(input_raw_t *input, HSYNTHETICPOINTERDEVICE device, const POINTER_TYPE_INFO *pointerInfo, UINT32 count) {
    if (!input || !input->fnInjectSyntheticPointerInput) {
      return false;
    }
    int retries = 0;
  retry:
    if (!input->fnInjectSyntheticPointerInput(device, pointerInfo, count)) {
      std::wstring desk_name;
      syncThreadDesktop(&desk_name);
      auto &last_desktop = last_known_input_desktop();
      if (last_desktop != desk_name && ++retries <= 2) {
        last_desktop = desk_name;
        goto retry;
      }
      return false;
    }
    return true;
  }

  void abs_mouse(input_t &input, const touch_port_t &touch_port, float x, float y) {
    if (touch_port.width <= 0 || touch_port.height <= 0) {
      return;
    }
    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    mi.dwFlags =
      MOUSEEVENTF_MOVE |
      MOUSEEVENTF_ABSOLUTE |

      // MOUSEEVENTF_VIRTUALDESK maps to the entirety of the desktop rather than the primary desktop
      MOUSEEVENTF_VIRTUALDESK;

    // x、y 已經含螢幕在整個桌面裡的位移（input.cpp 的 client_to_touchport 加過）：這裡再加一次的話，
    // 串流的螢幕不在桌面左上角時游標會跑到別的地方。
    auto scaled_x = std::lround(x * ((float) target_touch_port.width / (float) touch_port.width));
    auto scaled_y = std::lround(y * ((float) target_touch_port.height / (float) touch_port.height));

    mi.dx = scaled_x;
    mi.dy = scaled_y;

    send_input(i);
  }

  void move_mouse(input_t &input, int deltaX, int deltaY) {
    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    mi.dwFlags = MOUSEEVENTF_MOVE;
    mi.dx = deltaX;
    mi.dy = deltaY;

    send_input(i);
  }

  util::point_t get_mouse_loc(input_t &input) {
    throw std::runtime_error("not implemented yet, has to pass tests");
    // TODO: Tests are failing, something wrong here?
    POINT p;
    if (!GetCursorPos(&p)) {
      return util::point_t {0.0, 0.0};
    }

    return util::point_t {
      (double) p.x,
      (double) p.y
    };
  }

  /**
   * @brief 把這條執行緒掛到目前收輸入的桌面（UAC 提示與鎖定畫面在另一個桌面）。
   *
   * 不用 syncThreadDesktop()：那一支每次都換，還在用的 handle 又關不掉，每秒呼叫二十次會一直漏。這裡先問自己是不是
   * 已經在上面，換了才關掉上一個。執行緒結束時最多留下一個。
   */
  static bool follow_input_desktop() {
    BOOL receiving = FALSE;
    if (const HDESK mine = GetThreadDesktop(GetCurrentThreadId());
        mine && GetUserObjectInformationW(mine, UOI_IO, &receiving, sizeof(receiving), nullptr) && receiving) {
      return true;
    }
    thread_local HDESK opened = nullptr;
    const HDESK desktop = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desktop) {
      return false;
    }
    if (!SetThreadDesktop(desktop)) {
      CloseDesktop(desktop);
      return false;
    }
    if (opened) {
      CloseDesktop(opened);
    }
    opened = desktop;
    return true;
  }

  cursor_visibility::sample_e cursor_visibility_sample() {
    static std::atomic<bool> seen {false};
    CURSORINFO info {};
    info.cbSize = sizeof(info);
    const bool ok = follow_input_desktop() && GetCursorInfo(&info);
    const auto sample = cursor_visibility::from_windows(ok, info.flags, info.hCursor != nullptr, seen.load(std::memory_order_relaxed));
    if (sample == cursor_visibility::sample_e::shown) {
      seen.store(true, std::memory_order_relaxed);
    }
    return sample;
  }

  /// §CLIENT-CURSOR：把一支游標的點陣取出來轉成 BGRA 形狀（CopyIcon→GetIconInfo→GetDIBits）。
  /// GetIconInfo 之後兩張點陣的擁有權在呼叫端：成功失敗每一條路徑都要 DeleteObject，CopyIcon 的複本要 DestroyIcon。
  static bool client_cursor_fetch_shape(HCURSOR hcursor, client_cursor::shape_t &out) {
    const HCURSOR copy = CopyIcon(hcursor);
    if (!copy) {
      return false;
    }
    ICONINFO icon {};
    if (!GetIconInfo(copy, &icon)) {
      DestroyIcon(copy);
      return false;
    }
    DestroyIcon(copy);  // GetIconInfo 之後不再需要原複本，icon 裡的點陣歸呼叫端清理

    const HBITMAP mask_bmp = icon.hbmMask;
    const HBITMAP color_bmp = icon.hbmColor;
    const auto fail = [&]() {
      if (mask_bmp) {
        DeleteObject(mask_bmp);
      }
      if (color_bmp) {
        DeleteObject(color_bmp);
      }
      return false;
    };
    if (!mask_bmp) {
      return fail();
    }
    BITMAP bm_mask {};
    if (GetObjectW(mask_bmp, sizeof(bm_mask), &bm_mask) == 0) {
      return fail();
    }
    const bool has_color = color_bmp != nullptr;
    BITMAP bm_color {};
    if (has_color && GetObjectW(color_bmp, sizeof(bm_color), &bm_color) == 0) {
      return fail();
    }
    if (bm_mask.bmWidth <= 0 || bm_mask.bmHeight <= 0) {
      return fail();
    }
    const int width = bm_mask.bmWidth;
    const int mask_rows = bm_mask.bmHeight;
    // 色彩游標的遮罩就是游標的高度；單色游標的遮罩是 AND＋XOR 上下疊在一起（兩倍高）。
    const int height = has_color ? mask_rows : mask_rows / 2;
    if (height <= 0 || width > client_cursor::kMaxSourceDim || height > client_cursor::kMaxSourceDim ||
        (has_color && bm_color.bmHeight != height)) {
      return fail();
    }

    client_cursor::raw_image_t raw;
    raw.width = static_cast<std::uint16_t>(width);
    raw.height = static_cast<std::uint16_t>(height);
    raw.hot_x = static_cast<std::uint16_t>(std::min(icon.xHotspot, static_cast<DWORD>(65535)));
    raw.hot_y = static_cast<std::uint16_t>(std::min(icon.yHotspot, static_cast<DWORD>(65535)));

    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) {
      return fail();
    }
    const auto finish = [&](bool good) {
      DeleteDC(dc);
      if (mask_bmp) {
        DeleteObject(mask_bmp);
      }
      if (color_bmp) {
        DeleteObject(color_bmp);
      }
      return good;
    };

    {
      // 1bpp 的 GetDIBits 會把整份色表（黑＋白共兩格）寫回來：BITMAPINFO 本來只有一格 bmiColors，
      // 用 BITMAPINFOHEADER＋RGBQUAD[2] 的結構才不會寫出堆疊。
      struct bitmap_info_1bpp_t {
        BITMAPINFOHEADER header;
        RGBQUAD colors[2];
      };
      bitmap_info_1bpp_t bmi {};
      bmi.header.biSize = sizeof(BITMAPINFOHEADER);
      bmi.header.biWidth = width;
      bmi.header.biHeight = -mask_rows;  // 由上往下
      bmi.header.biPlanes = 1;
      bmi.header.biBitCount = 1;
      bmi.header.biCompression = BI_RGB;
      bmi.colors[0] = RGBQUAD {0, 0, 0, 0};          // 黑（RGBQUAD 欄位順序是 Blue、Green、Red、Reserved）
      bmi.colors[1] = RGBQUAD {255, 255, 255, 0};    // 白
      const std::size_t stride = (static_cast<std::size_t>(width) + 31) / 32 * 4;  // 每列以 DWORD 對齊
      raw.mask_stride = stride;
      raw.mask.assign(stride * static_cast<std::size_t>(mask_rows), 0);
      if (GetDIBits(dc, mask_bmp, 0, static_cast<UINT>(mask_rows), raw.mask.data(), reinterpret_cast<BITMAPINFO *>(&bmi), DIB_RGB_COLORS) != static_cast<UINT>(mask_rows)) {
        return finish(false);
      }
    }
    if (has_color) {
      BITMAPINFO bmi {};
      bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      bmi.bmiHeader.biWidth = width;
      bmi.bmiHeader.biHeight = -height;  // 由上往下
      bmi.bmiHeader.biPlanes = 1;
      bmi.bmiHeader.biBitCount = 32;
      bmi.bmiHeader.biCompression = BI_RGB;
      raw.color.assign(static_cast<std::size_t>(width) * height * 4, 0);
      if (GetDIBits(dc, color_bmp, 0, static_cast<UINT>(height), raw.color.data(), &bmi, DIB_RGB_COLORS) != static_cast<UINT>(height)) {
        return finish(false);
      }
    }
    if (!finish(true)) {
      return false;
    }
    return client_cursor::windows_to_bgra(raw, out);
  }

  client_cursor_sample_t client_cursor_sample() {
    client_cursor_sample_t out;
    static std::atomic<bool> seen {false};
    // 每條取樣執行緒自己一份（多場同時取樣時互不干擾，也不必上鎖）；執行緒結束時隨執行緒收掉。
    thread_local HCURSOR last_cursor = nullptr;     // 上次成功取到形狀的游標
    thread_local HCURSOR attempt_cursor = nullptr;  // 上次嘗試取點陣的游標
    thread_local std::uint64_t next_fetch_ms = 0;
    thread_local client_cursor::shape_t shape;
    thread_local bool has_shape = false;

    CURSORINFO info {};
    info.cbSize = sizeof(info);
    const bool ok = follow_input_desktop() && GetCursorInfo(&info);
    out.visibility = cursor_visibility::from_windows(ok, info.flags, info.hCursor != nullptr, seen.load(std::memory_order_relaxed));
    if (out.visibility == cursor_visibility::sample_e::shown) {
      seen.store(true, std::memory_order_relaxed);
    }
    if (!ok) {
      return out;
    }
    out.ok = true;
    // 輸入端的主機座標從整個桌面的左上角算起（display_base.cpp 的 offset_x 也扣掉同一個值），
    // 系統回報的從主螢幕算起：左邊或上面還有螢幕時兩者不同，先換成同一個原點。
    const int origin_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int origin_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    out.x = info.ptScreenPos.x - origin_x;
    out.y = info.ptScreenPos.y - origin_y;

    RECT clip {};
    if (GetClipCursor(&clip)) {
      out.clip_valid = true;
      out.clip_left = clip.left - origin_x;
      out.clip_top = clip.top - origin_y;
      out.clip_right = clip.right - origin_x;
      out.clip_bottom = clip.bottom - origin_y;
    }
    if (const HMONITOR mon = MonitorFromPoint(info.ptScreenPos, MONITOR_DEFAULTTONULL)) {
      MONITORINFO mi {};
      mi.cbSize = sizeof(mi);
      if (GetMonitorInfo(mon, &mi)) {
        out.screen_width = mi.rcMonitor.right - mi.rcMonitor.left;
        out.screen_height = mi.rcMonitor.bottom - mi.rcMonitor.top;
      }
    }

    if (!info.hCursor) {
      attempt_cursor = nullptr;
      last_cursor = nullptr;
      return out;
    }

    const auto now_ms = cursor_visibility::clock_ms();
    bool fetch_ok = false;
    client_cursor::shape_t fetched;
    if (info.hCursor != attempt_cursor || now_ms >= next_fetch_ms) {
      attempt_cursor = info.hCursor;
      next_fetch_ms = now_ms + 500;  // 點陣每 500 ms 才重新取（失敗也是 500 ms 後再試，不要每 8 ms 硬打 GDI）
      fetch_ok = client_cursor_fetch_shape(info.hCursor, fetched);
    }
    if (fetch_ok) {
      const bool first = info.hCursor != last_cursor;
      // HCURSOR 的值會被系統重複使用：同一個值過了 500 ms 內容可能已經是另一支游標；
      // 動畫游標同一個 hCursor 也會換內容。這兩種情況都當成新形狀送（動畫游標因此最多每秒換 2 格）。
      const bool changed_content = !has_shape || fetched != shape;
      last_cursor = info.hCursor;
      if (first || changed_content) {
        shape = std::move(fetched);
        has_shape = true;
      }
      out.has_shape = true;
      out.shape = shape;
      out.shape_fresh = first || changed_content;
    } else if (has_shape && info.hCursor == last_cursor) {
      out.has_shape = true;
      out.shape = shape;
    } else {
      // 換了 hCursor 卻還沒取到點陣（取失敗、或還在等下一次 500 ms 重試）：不可以繼續用上一支的形狀，
      // 這一格回報 unknown（取到之後下一格就恢復），形狀也留空。
      out.shape_unknown = true;
      out.visibility = cursor_visibility::sample_e::unknown;
    }
    return out;
  }

  void inject_mouse_button(int button, bool release) {
    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    if (button == 1) {
      mi.dwFlags = release ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_LEFTDOWN;
      // §STREAM-MENU-HOOK：讓 WH_MOUSE_LL 認得這是我們注入的左鍵而直接放行。
      // 不標的話 SendInput 會同步進到 hook 回呼，再走一次判斷，而且可能把這一下吞掉。
      // 按下與放開都要標（放開若沒標，可能清掉另一個來源留下的吞鍵旗標）。
      mi.dwExtraInfo = stream_menu::k_own_input_tag;
    } else if (button == 2) {
      mi.dwFlags = release ? MOUSEEVENTF_MIDDLEUP : MOUSEEVENTF_MIDDLEDOWN;
    } else if (button == 3) {
      mi.dwFlags = release ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_RIGHTDOWN;
    } else if (button == 4) {
      mi.dwFlags = release ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
      mi.mouseData = XBUTTON1;
    } else if (button == 5) {
      mi.dwFlags = release ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
      mi.mouseData = XBUTTON2;
    } else {
      // §REVIEW-1215 R013：非法按鍵不再一律映射成 XBUTTON2，避免送出沒有對應放開的按鍵
      return;
    }

    send_input(i);
  }

  void button_mouse(input_t &input, int button, bool release) {
    // §REVIEW-1215 R013：button_mouse 只追蹤 1..5（左／中／右／XBUTTON1／XBUTTON2），非法值直接忽略
    if (button < 1 || button > 5) {
      return;
    }
    // §STREAM-MENU：2D 串流期間，左鍵按在開始選單的電源圖示上時不注入，改顯示串流控制選單
    // （那一下的放開也吞掉）。一般點擊只多一次 WindowFromPoint 與行程比對；認不出來就照原樣注入。
    if (stream_menu::on_mouse_button(button, release)) {
      return;
    }

    if (auto *raw = (input_raw_t *) input.get(); raw && button >= 1 && button <= 5) {
      raw->mouse_down[button] = !release;
    }
    inject_mouse_button(button, release);
  }

  void scroll(input_t &input, int distance) {
    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    mi.dwFlags = MOUSEEVENTF_WHEEL;
    mi.mouseData = distance;

    send_input(i);
  }

  void hscroll(input_t &input, int distance) {
    INPUT i {};

    i.type = INPUT_MOUSE;
    auto &mi = i.mi;

    mi.dwFlags = MOUSEEVENTF_HWHEEL;
    mi.mouseData = distance;

    send_input(i);
  }

  // §KBD-IME-STATE：這一輪「中/英」按下的決定。task_pool 只有一條輸入執行緒，按下、key repeat 的重送、
  // 放開與 session 結束補送的放開都在這裡，不用鎖。
  // swallowed＝狀態切換成功，這個按下、之後的重複、對應的放開都不要注入。
  // injected＝切換失敗，已經退回注入按鍵。重複不要再問一次輸入法：若第二次問到成功，
  // 對應的放開會被吞掉，退回注入的左 Shift 就鬆不開。
  static bool take_ime_toggle(bool release) {
    enum class decision_e { none, swallowed, injected };
    static decision_e decision = decision_e::none;

    if (!release) {
      if (decision == decision_e::swallowed) {
        return true;
      }
      if (decision == decision_e::injected) {
        return false;
      }
      if (ime_toggle_by_state()) {
        decision = decision_e::swallowed;
        return true;
      }
      decision = decision_e::injected;
      return false;
    }

    const bool swallow = decision == decision_e::swallowed;
    decision = decision_e::none;
    return swallow;
  }

  void inject_key_event(uint16_t modcode, bool release, uint8_t flags) {
    INPUT i {};
    i.type = INPUT_KEYBOARD;
    auto &ki = i.ki;

    // If the client did not normalize this VK code to a US English layout, we can't accurately convert it to a scancode.
    // If we're set to always send scancodes, we will use the current keyboard layout to convert to a scancode. This will
    // assume the client and host have the same keyboard layout, but it's probably better than always using US English.
    if (!(flags & SS_KBE_FLAG_NON_NORMALIZED)) {
      // Mask off the extended key byte
      ki.wScan = VK_TO_SCANCODE_MAP[modcode & 0xFF];
    } else if (config::input.always_send_scancodes && modcode != VK_LWIN && modcode != VK_RWIN && modcode != VK_PAUSE) {
      // For some reason, MapVirtualKey(VK_LWIN, MAPVK_VK_TO_VSC) doesn't seem to work :/
      ki.wScan = MapVirtualKey(modcode, MAPVK_VK_TO_VSC);
    }

    // Modifier keys (Shift/Ctrl/Alt) must be sent via virtual key code (wVk) rather than
    // scancode-only mode. The Windows IME subsystem relies on wVk to detect modifier key
    // press/release patterns (e.g., "tap Shift to toggle input method"). When sent as
    // scancode-only, the IME may fail to recognize the event — particularly for Right Shift.
    // We still populate wScan for completeness, but do not set KEYEVENTF_SCANCODE.
    bool is_modifier_key = (modcode == VK_SHIFT || modcode == VK_LSHIFT || modcode == VK_RSHIFT ||
                            modcode == VK_CONTROL || modcode == VK_LCONTROL || modcode == VK_RCONTROL ||
                            modcode == VK_MENU || modcode == VK_LMENU || modcode == VK_RMENU);

    if (is_modifier_key) {
      ki.wVk = modcode;
      // wScan is already populated above for informational purposes
    } else if (ki.wScan) {
      // If we can map this to a scancode, send it as a scancode for maximum game compatibility.
      ki.dwFlags = KEYEVENTF_SCANCODE;
    } else {
      // If there is no scancode mapping or it's non-normalized, send it as a regular VK event.
      ki.wVk = modcode;
    }

    // https://docs.microsoft.com/en-us/windows/win32/inputdev/about-keyboard-input#keystroke-message-flags
    switch (modcode) {
      case VK_LWIN:
      case VK_RWIN:
      case VK_RMENU:
      case VK_RCONTROL:
      case VK_INSERT:
      case VK_DELETE:
      case VK_HOME:
      case VK_END:
      case VK_PRIOR:
      case VK_NEXT:
      case VK_UP:
      case VK_DOWN:
      case VK_LEFT:
      case VK_RIGHT:
      case VK_DIVIDE:
      case VK_APPS:
      // §REVIEW-1215 R013：媒體、瀏覽器、音量與啟動鍵同樣需要 E0 前綴，缺 extended 會被解讀成一般按鍵。
      // PrintScreen 不列入：對照表給它的是 0x54（Alt+PrtSc 用的非 E0 掃描碼），加上 E0 會變成不存在的按鍵。
      case VK_BROWSER_BACK:
      case VK_BROWSER_FORWARD:
      case VK_BROWSER_REFRESH:
      case VK_BROWSER_STOP:
      case VK_BROWSER_SEARCH:
      case VK_BROWSER_FAVORITES:
      case VK_BROWSER_HOME:
      case VK_VOLUME_MUTE:
      case VK_VOLUME_DOWN:
      case VK_VOLUME_UP:
      case VK_MEDIA_NEXT_TRACK:
      case VK_MEDIA_PREV_TRACK:
      case VK_MEDIA_STOP:
      case VK_MEDIA_PLAY_PAUSE:
      case VK_LAUNCH_MAIL:
      case VK_LAUNCH_MEDIA_SELECT:
      case VK_LAUNCH_APP1:
      case VK_LAUNCH_APP2:
        ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        break;
      default:
        break;
    }

    if (release) {
      ki.dwFlags |= KEYEVENTF_KEYUP;
    }

    // [VIPLE-DIAG] Log modifier key events for IME debugging
    if (is_modifier_key) {
      BOOST_LOG(info) << "[VIPLE-DIAG] keyboard_update: modcode=0x" << std::hex << modcode << std::dec
                      << " (" << (modcode == VK_LSHIFT ? "LSHIFT" :
                                  modcode == VK_RSHIFT ? "RSHIFT" :
                                  modcode == VK_SHIFT ? "SHIFT" :
                                  modcode == VK_LCONTROL ? "LCTRL" :
                                  modcode == VK_RCONTROL ? "RCTRL" :
                                  modcode == VK_CONTROL ? "CTRL" :
                                  modcode == VK_LMENU ? "LALT" :
                                  modcode == VK_RMENU ? "RALT" : "ALT") << ")"
                      << " release=" << release
                      << " wVk=0x" << std::hex << ki.wVk << " wScan=0x" << ki.wScan
                      << " dwFlags=0x" << ki.dwFlags << std::dec
                      << " flags=0x" << (int)flags;
    }

    send_input(i);
  }

  void keyboard_update(input_t &input, uint16_t modcode, bool release, uint8_t flags) {
    // §KBD-IME-STATE：螢幕鍵盤「中/英」。切成功就吞掉；失敗則清掉位元，退回下面原本的注入。
    // VR session 不另做判斷。位元要在 SS_KBE_FLAG_NON_NORMALIZED 的判斷之前清掉。
    if ((flags & VIPLE_KBE_FLAG_IME_TOGGLE) != 0) {
      flags = static_cast<uint8_t>(flags & static_cast<uint8_t>(~VIPLE_KBE_FLAG_IME_TOGGLE));
      if (take_ime_toggle(release)) {
        return;
      }
    }

    // §STREAM-MENU：2D 串流期間，在桌面按 Alt+F4 的那個 F4 不注入（Windows 會跳「關閉 Windows」），
    // 改顯示串流控制選單。放在這裡而不是上層：按鍵重複與 session 結束時補送的放開也都經過這個函式。
    if (stream_menu::on_key(modcode, release)) {
      return;
    }

    if (auto *raw = (input_raw_t *) input.get()) {
      const auto packed = static_cast<std::uint32_t>(modcode) | (static_cast<std::uint32_t>(flags) << 16);
      if (release) {
        raw->keys_down.erase(packed);
      } else {
        raw->keys_down.insert(packed);
      }
    }
    inject_key_event(modcode, release, flags);
  }

  void release_all_buttons(input_t &input) {
    auto *raw = (input_raw_t *) input.get();
    if (!raw) {
      return;
    }

    int mice = 0;
    for (int button = 1; button <= 5; ++button) {
      if (!raw->mouse_down[button]) {
        continue;
      }
      raw->mouse_down[button] = false;
      // 不走 button_mouse：選單可能把放開吞掉，桌面就一直按著。
      inject_mouse_button(button, true);
      ++mice;
    }

    const auto keys = raw->keys_down;
    raw->keys_down.clear();
    // 旗標在注入前就清掉了，追蹤裡不會留著。斷線時直接把「這一輪中/英」的決定清成沒有。
    take_ime_toggle(true);
    for (const auto packed : keys) {
      const auto modcode = static_cast<std::uint16_t>(packed & 0xFFFFu);
      const auto flags = static_cast<std::uint8_t>((packed >> 16) & 0xFFu);
      inject_key_event(modcode, true, flags);
      // 清 Alt 遮罩。放開已經送出，這裡就算回傳 true 也不再吞。
      stream_menu::on_key(modcode, true);
    }

    int pads = 0;
    if (raw->vigem) {
      for (auto &gamepad : raw->vigem->gamepads) {
        if (!gamepad.gp || !vigem_target_is_attached(gamepad.gp.get())) {
          continue;
        }
        raw->vigem->neutralize_gamepad(gamepad);
        ++pads;
      }
    }

    BOOST_LOG(info) << "[VIPLE-INPUT] release-all mouse="sv << mice << " keys="sv << keys.size() << " pads="sv << pads;
  }

  struct client_input_raw_t;

  void release_synthetic_contacts(client_input_raw_t *raw);

  struct client_input_raw_t: public client_input_t {
    client_input_raw_t(input_t &input) {
      global = (input_raw_t *) input.get();
    }

    ~client_input_raw_t() override {
      release_synthetic_contacts(this);

      if (pen && global && global->fnDestroySyntheticPointerDevice) {
        global->fnDestroySyntheticPointerDevice(pen);
        pen = nullptr;
      }
      if (touch && global && global->fnDestroySyntheticPointerDevice) {
        global->fnDestroySyntheticPointerDevice(touch);
        touch = nullptr;
      }
    }

    input_raw_t *global;

    // Device state and handles for pen and touch input must be stored in the per-client
    // input context, because each connected client may be sending their own independent
    // pen/touch events. To maintain separation, we expose separate pen and touch devices
    // for each client.

    HSYNTHETICPOINTERDEVICE pen {};
    POINTER_TYPE_INFO penInfo {};
    thread_pool_util::ThreadPool::task_id_t penRepeatTask {};

    HSYNTHETICPOINTERDEVICE touch {};
    POINTER_TYPE_INFO touchInfo[10] {};
    UINT32 activeTouchSlots {};
    thread_pool_util::ThreadPool::task_id_t touchRepeatTask {};
  };

  /**
   * @brief Allocates a context to store per-client input data.
   * @param input The global input context.
   * @return A unique pointer to a per-client input data context.
   */
  std::unique_ptr<client_input_t> allocate_client_input_context(input_t &input) {
    return std::make_unique<client_input_raw_t>(input);
  }

  /**
   * @brief Compacts the touch slots into a contiguous block and updates the active count.
   * @details Since this swaps entries around, all slot pointers/references are invalid after compaction.
   * @param raw The client-specific input context.
   */
  void perform_touch_compaction(client_input_raw_t *raw) {
    // Windows requires all active touches be contiguous when fed into InjectSyntheticPointerInput().
    UINT32 i;
    for (i = 0; i < ARRAYSIZE(raw->touchInfo); i++) {
      if (raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE) {
        // This is an empty slot. Look for a later entry to move into this slot.
        for (UINT32 j = i + 1; j < ARRAYSIZE(raw->touchInfo); j++) {
          if (raw->touchInfo[j].touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
            std::swap(raw->touchInfo[i], raw->touchInfo[j]);
            break;
          }
        }

        // If we didn't find anything, we've reached the end of active slots.
        if (raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE) {
          break;
        }
      }
    }

    // Update the number of active touch slots
    raw->activeTouchSlots = i;
  }

  /**
   * @brief Gets a pointer slot by client-relative pointer ID, claiming a new one if necessary.
   * @param raw The raw client-specific input context.
   * @param pointerId The client's pointer ID.
   * @param eventType The LI_TOUCH_EVENT value from the client.
   * @return A pointer to the slot entry.
   */
  POINTER_TYPE_INFO *pointer_by_id(client_input_raw_t *raw, uint32_t pointerId, uint8_t eventType) {
    // Compact active touches into a single contiguous block
    perform_touch_compaction(raw);

    // Try to find a matching pointer ID
    for (UINT32 i = 0; i < ARRAYSIZE(raw->touchInfo); i++) {
      if (raw->touchInfo[i].touchInfo.pointerInfo.pointerId == pointerId &&
          raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
        if (eventType == LI_TOUCH_EVENT_DOWN && (raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT)) {
          BOOST_LOG(warning) << "Pointer "sv << pointerId << " already down. Did the client drop an up/cancel event?"sv;
        }

        return &raw->touchInfo[i];
      }
    }

    if (eventType != LI_TOUCH_EVENT_HOVER && eventType != LI_TOUCH_EVENT_DOWN) {
      BOOST_LOG(warning) << "Unexpected new pointer "sv << pointerId << " for event "sv << (uint32_t) eventType << ". Did the client drop a down/hover event?"sv;
    }

    // If there was none, grab an unused entry and increment the active slot count
    for (UINT32 i = 0; i < ARRAYSIZE(raw->touchInfo); i++) {
      if (raw->touchInfo[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE) {
        raw->touchInfo[i].touchInfo.pointerInfo.pointerId = pointerId;
        raw->activeTouchSlots = i + 1;
        return &raw->touchInfo[i];
      }
    }

    return nullptr;
  }

  /**
   * @brief Populate common `POINTER_INFO` members shared between pen and touch events.
   * @param pointerInfo The pointer info to populate.
   * @param touchPort The current viewport for translating to screen coordinates.
   * @param eventType The type of touch/pen event.
   * @param x The normalized 0.0-1.0 X coordinate.
   * @param y The normalized 0.0-1.0 Y coordinate.
   */
  void populate_common_pointer_info(POINTER_INFO &pointerInfo, const touch_port_t &touchPort, uint8_t eventType, float x, float y) {
    // §REVIEW-1215 R013：座標先檢查 finite 並限制在 0..1，避免 NaN/Inf 轉成 LONG 的未定義行為
    const float safe_x = std::isfinite(x) ? std::clamp(x, 0.0f, 1.0f) : 0.0f;
    const float safe_y = std::isfinite(y) ? std::clamp(y, 0.0f, 1.0f) : 0.0f;
    switch (eventType) {
      case LI_TOUCH_EVENT_HOVER:
        pointerInfo.pointerFlags &= ~POINTER_FLAG_INCONTACT;
        pointerInfo.pointerFlags |= POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE;
        pointerInfo.ptPixelLocation.x = safe_x * touchPort.width + touchPort.offset_x;
        pointerInfo.ptPixelLocation.y = safe_y * touchPort.height + touchPort.offset_y;
        break;
      case LI_TOUCH_EVENT_DOWN:
        pointerInfo.pointerFlags |= POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_DOWN;
        pointerInfo.ptPixelLocation.x = safe_x * touchPort.width + touchPort.offset_x;
        pointerInfo.ptPixelLocation.y = safe_y * touchPort.height + touchPort.offset_y;
        break;
      case LI_TOUCH_EVENT_UP:
        // We expect to get another LI_TOUCH_EVENT_HOVER if the pointer remains in range
        pointerInfo.pointerFlags &= ~(POINTER_FLAG_INCONTACT | POINTER_FLAG_INRANGE);
        pointerInfo.pointerFlags |= POINTER_FLAG_UP;
        break;
      case LI_TOUCH_EVENT_MOVE:
        pointerInfo.pointerFlags |= POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE;
        pointerInfo.ptPixelLocation.x = safe_x * touchPort.width + touchPort.offset_x;
        pointerInfo.ptPixelLocation.y = safe_y * touchPort.height + touchPort.offset_y;
        break;
      case LI_TOUCH_EVENT_CANCEL:
      case LI_TOUCH_EVENT_CANCEL_ALL:
        // If we were in contact with the touch surface at the time of the cancellation,
        // we'll set POINTER_FLAG_UP, otherwise set POINTER_FLAG_UPDATE.
        if (pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) {
          pointerInfo.pointerFlags |= POINTER_FLAG_UP;
        } else {
          pointerInfo.pointerFlags |= POINTER_FLAG_UPDATE;
        }
        pointerInfo.pointerFlags &= ~(POINTER_FLAG_INCONTACT | POINTER_FLAG_INRANGE);
        pointerInfo.pointerFlags |= POINTER_FLAG_CANCELED;
        break;
      case LI_TOUCH_EVENT_HOVER_LEAVE:
        pointerInfo.pointerFlags &= ~(POINTER_FLAG_INCONTACT | POINTER_FLAG_INRANGE);
        pointerInfo.pointerFlags |= POINTER_FLAG_UPDATE;
        break;
      case LI_TOUCH_EVENT_BUTTON_ONLY:
        // On Windows, we can only pass buttons if we have an active pointer
        if (pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
          pointerInfo.pointerFlags |= POINTER_FLAG_UPDATE;
        }
        break;
      default:
        BOOST_LOG(warning) << "Unknown touch event: "sv << (uint32_t) eventType;
        break;
    }
  }

  // Active pointer interactions sent via InjectSyntheticPointerInput() seem to be automatically
  // cancelled by Windows if not repeated/updated within about a second. To avoid this, refresh
  // the injected input periodically.
  constexpr auto ISPI_REPEAT_INTERVAL = 50ms;

  /**
   * @brief Repeats the current touch state to avoid the interactions timing out.
   * @param raw The raw client-specific input context.
   */
  void repeat_touch(client_input_raw_t *raw) {
    if (!inject_synthetic_pointer_input(raw->global, raw->touch, raw->touchInfo, raw->activeTouchSlots)) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to refresh virtual touch input: "sv << err;
    }

    raw->touchRepeatTask = task_pool.pushDelayed(repeat_touch, ISPI_REPEAT_INTERVAL, raw).task_id;
  }

  /**
   * @brief Repeats the current pen state to avoid the interactions timing out.
   * @param raw The raw client-specific input context.
   */
  void repeat_pen(client_input_raw_t *raw) {
    if (!inject_synthetic_pointer_input(raw->global, raw->pen, &raw->penInfo, 1)) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to refresh virtual pen input: "sv << err;
    }

    raw->penRepeatTask = task_pool.pushDelayed(repeat_pen, ISPI_REPEAT_INTERVAL, raw).task_id;
  }

  /**
   * @brief Cancels all active touches.
   * @param raw The raw client-specific input context.
   */
  void cancel_all_active_touches(client_input_raw_t *raw) {
    // Cancel touch repeat callbacks
    if (raw->touchRepeatTask) {
      task_pool.cancel(raw->touchRepeatTask);
      raw->touchRepeatTask = nullptr;
    }

    // Compact touches to update activeTouchSlots
    perform_touch_compaction(raw);

    // If we have active slots, cancel them all
    if (raw->activeTouchSlots > 0) {
      for (UINT32 i = 0; i < raw->activeTouchSlots; i++) {
        populate_common_pointer_info(raw->touchInfo[i].touchInfo.pointerInfo, {}, LI_TOUCH_EVENT_CANCEL_ALL, 0.0f, 0.0f);
        raw->touchInfo[i].touchInfo.touchMask = TOUCH_MASK_NONE;
      }
      if (!inject_synthetic_pointer_input(raw->global, raw->touch, raw->touchInfo, raw->activeTouchSlots)) {
        auto err = GetLastError();
        BOOST_LOG(warning) << "Failed to cancel all virtual touch input: "sv << err;
      }
    }

    // Zero all touch state
    std::memset(raw->touchInfo, 0, sizeof(raw->touchInfo));
    raw->activeTouchSlots = 0;
  }

  void release_synthetic_contacts(client_input_raw_t *raw) {
    if (!raw) {
      return;
    }

    if (raw->touch) {
      cancel_all_active_touches(raw);
    } else if (raw->touchRepeatTask) {
      task_pool.cancel(raw->touchRepeatTask);
      raw->touchRepeatTask = nullptr;
    }

    if (raw->penRepeatTask) {
      task_pool.cancel(raw->penRepeatTask);
      raw->penRepeatTask = nullptr;
    }

    if (raw->pen && raw->global && (raw->penInfo.penInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE)) {
      raw->penInfo.type = PT_PEN;
      raw->penInfo.penInfo.pointerInfo.pointerType = PT_PEN;
      populate_common_pointer_info(raw->penInfo.penInfo.pointerInfo, {}, LI_TOUCH_EVENT_CANCEL_ALL, 0.0f, 0.0f);
      if (!inject_synthetic_pointer_input(raw->global, raw->pen, &raw->penInfo, 1)) {
        BOOST_LOG(warning) << "[VIPLE-INPUT] failed to lift virtual pen before destroy: "sv << GetLastError();
      }
      raw->penInfo.penInfo.pointerInfo.pointerFlags = POINTER_FLAG_NONE;
      raw->penInfo.penInfo.penFlags = 0;
    }
  }

  void release_client_buttons(client_input_t *input) {
    release_synthetic_contacts((client_input_raw_t *) input);
  }

  // These are edge-triggered pointer state flags that should always be cleared next frame
  constexpr auto EDGE_TRIGGERED_POINTER_FLAGS = POINTER_FLAG_DOWN | POINTER_FLAG_UP | POINTER_FLAG_CANCELED | POINTER_FLAG_UPDATE;

  /**
   * @brief Sends a touch event to the OS.
   * @param input The client-specific input context.
   * @param touch_port The current viewport for translating to screen coordinates.
   * @param touch The touch event.
   */
  void touch_update(client_input_t *input, const touch_port_t &touch_port, const touch_input_t &touch) {
    if (!input) {
      return;
    }
    auto raw = (client_input_raw_t *) input;
    if (!raw->global) {
      return;
    }

    // §REVIEW-1215 R013：客戶端封包的浮點欄位若為 NaN/Inf 直接丟棄事件；有限值先限制範圍再轉整數
    if (!std::isfinite(touch.x) || !std::isfinite(touch.y) || !std::isfinite(touch.pressureOrDistance) ||
        !std::isfinite(touch.contactAreaMajor) || !std::isfinite(touch.contactAreaMinor)) {
      BOOST_LOG(warning) << "Ignoring touch event with non-finite coordinates or pressure"sv;
      return;
    }
    const float touch_x = std::clamp(touch.x, 0.0f, 1.0f);
    const float touch_y = std::clamp(touch.y, 0.0f, 1.0f);
    const float touch_pressure = std::clamp(touch.pressureOrDistance, 0.0f, 1.0f);
    const float touch_contact_major = std::clamp(touch.contactAreaMajor, 0.0f, 65535.0f);
    const float touch_contact_minor = std::clamp(touch.contactAreaMinor, 0.0f, 65535.0f);
    const uint16_t touch_rotation = touch.rotation == LI_ROT_UNKNOWN ? LI_ROT_UNKNOWN : static_cast<uint16_t>(touch.rotation % 360);

    // Bail if we're not running on an OS that supports virtual touch input
    if (!raw->global->fnCreateSyntheticPointerDevice ||
        !raw->global->fnInjectSyntheticPointerInput ||
        !raw->global->fnDestroySyntheticPointerDevice) {
      BOOST_LOG(warning) << "Touch input requires Windows 10 1809 or later"sv;
      return;
    }

    // If there's not already a virtual touch device, create one now
    if (!raw->touch) {
      if (touch.eventType != LI_TOUCH_EVENT_CANCEL_ALL) {
        BOOST_LOG(info) << "Creating virtual touch input device"sv;
        raw->touch = raw->global->fnCreateSyntheticPointerDevice(PT_TOUCH, ARRAYSIZE(raw->touchInfo), POINTER_FEEDBACK_DEFAULT);
        if (!raw->touch) {
          auto err = GetLastError();
          BOOST_LOG(warning) << "Failed to create virtual touch device: "sv << err;
          return;
        }
      } else {
        // No need to cancel anything if we had no touch input device
        return;
      }
    }

    // Cancel touch repeat callbacks
    if (raw->touchRepeatTask) {
      task_pool.cancel(raw->touchRepeatTask);
      raw->touchRepeatTask = nullptr;
    }

    // If this is a special request to cancel all touches, do that and return
    if (touch.eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
      cancel_all_active_touches(raw);
      return;
    }

    // Find or allocate an entry for this touch pointer ID
    auto pointer = pointer_by_id(raw, touch.pointerId, touch.eventType);
    if (!pointer) {
      BOOST_LOG(error) << "No unused pointer entries! Cancelling all active touches!"sv;
      cancel_all_active_touches(raw);
      pointer = pointer_by_id(raw, touch.pointerId, touch.eventType);
      if (!pointer) {
        return;
      }
    }

    pointer->type = PT_TOUCH;

    auto &touchInfo = pointer->touchInfo;
    touchInfo.pointerInfo.pointerType = PT_TOUCH;

    // Populate shared pointer info fields
    populate_common_pointer_info(touchInfo.pointerInfo, touch_port, touch.eventType, touch_x, touch_y);

    touchInfo.touchMask = TOUCH_MASK_NONE;

    // Pressure and contact area only apply to in-contact pointers.
    //
    // The clients also pass distance and tool size for hovers, but Windows doesn't
    // provide APIs to receive that data.
    if (touchInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) {
      if (touch_pressure != 0.0f) {
        touchInfo.touchMask |= TOUCH_MASK_PRESSURE;

        // Convert the 0.0f..1.0f float to the 0..1024 range that Windows uses
        touchInfo.pressure = (UINT32) (touch_pressure * 1024);
      } else {
        // The default touch pressure is 512
        touchInfo.pressure = 512;
      }

      if (touch_contact_major != 0.0f && touch_contact_minor != 0.0f) {
        // For the purposes of contact area calculation, we will assume the touches
        // are at a 45 degree angle if rotation is unknown. This will scale the major
        // axis value by width and height equally.
        float rotationAngleDegs = touch_rotation == LI_ROT_UNKNOWN ? 45 : touch_rotation;

        float majorAxisAngle = rotationAngleDegs * (M_PI / 180);
        float minorAxisAngle = majorAxisAngle + (M_PI / 2);

        // Estimate the contact rectangle
        float contactWidth = (std::cos(majorAxisAngle) * touch_contact_major) + (std::cos(minorAxisAngle) * touch_contact_minor);
        float contactHeight = (std::sin(majorAxisAngle) * touch_contact_major) + (std::sin(minorAxisAngle) * touch_contact_minor);

        // Convert into screen coordinates centered at the touch location and constrained by screen dimensions
        touchInfo.rcContact.left = std::max<LONG>(touch_port.offset_x, touchInfo.pointerInfo.ptPixelLocation.x - std::floor(contactWidth / 2));
        touchInfo.rcContact.right = std::min<LONG>(touch_port.offset_x + touch_port.width, touchInfo.pointerInfo.ptPixelLocation.x + std::ceil(contactWidth / 2));
        touchInfo.rcContact.top = std::max<LONG>(touch_port.offset_y, touchInfo.pointerInfo.ptPixelLocation.y - std::floor(contactHeight / 2));
        touchInfo.rcContact.bottom = std::min<LONG>(touch_port.offset_y + touch_port.height, touchInfo.pointerInfo.ptPixelLocation.y + std::ceil(contactHeight / 2));

        touchInfo.touchMask |= TOUCH_MASK_CONTACTAREA;
      }
    } else {
      touchInfo.pressure = 0;
      touchInfo.rcContact = {};
    }

    if (touch_rotation != LI_ROT_UNKNOWN) {
      touchInfo.touchMask |= TOUCH_MASK_ORIENTATION;
      touchInfo.orientation = touch_rotation;
    } else {
      touchInfo.orientation = 0;
    }

    if (!inject_synthetic_pointer_input(raw->global, raw->touch, raw->touchInfo, raw->activeTouchSlots)) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to inject virtual touch input: "sv << err;
      return;
    }

    // Clear pointer flags that should only remain set for one frame
    touchInfo.pointerInfo.pointerFlags &= ~EDGE_TRIGGERED_POINTER_FLAGS;

    // If we still have an active touch, refresh the touch state periodically
    if (raw->activeTouchSlots > 1 || touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
      raw->touchRepeatTask = task_pool.pushDelayed(repeat_touch, ISPI_REPEAT_INTERVAL, raw).task_id;
    }
  }

  /**
   * @brief Sends a pen event to the OS.
   * @param input The client-specific input context.
   * @param touch_port The current viewport for translating to screen coordinates.
   * @param pen The pen event.
   */
  void pen_update(client_input_t *input, const touch_port_t &touch_port, const pen_input_t &pen) {
    if (!input) {
      return;
    }
    auto raw = (client_input_raw_t *) input;
    if (!raw->global) {
      return;
    }

    // §REVIEW-1215 R013：客戶端封包的浮點欄位若為 NaN/Inf 直接丟棄事件；有限值先限制範圍再轉整數
    if (!std::isfinite(pen.x) || !std::isfinite(pen.y) || !std::isfinite(pen.pressureOrDistance) ||
        !std::isfinite(pen.contactAreaMajor) || !std::isfinite(pen.contactAreaMinor)) {
      BOOST_LOG(warning) << "Ignoring pen event with non-finite coordinates or pressure"sv;
      return;
    }
    const float pen_x = std::clamp(pen.x, 0.0f, 1.0f);
    const float pen_y = std::clamp(pen.y, 0.0f, 1.0f);
    const float pen_pressure = std::clamp(pen.pressureOrDistance, 0.0f, 1.0f);
    const uint16_t pen_rotation = pen.rotation == LI_ROT_UNKNOWN ? LI_ROT_UNKNOWN : static_cast<uint16_t>(pen.rotation % 360);
    const uint8_t pen_tilt = (pen.tilt != LI_TILT_UNKNOWN && pen.tilt <= 90) ? pen.tilt : static_cast<uint8_t>(LI_TILT_UNKNOWN);

    // Bail if we're not running on an OS that supports virtual pen input
    if (!raw->global->fnCreateSyntheticPointerDevice ||
        !raw->global->fnInjectSyntheticPointerInput ||
        !raw->global->fnDestroySyntheticPointerDevice) {
      BOOST_LOG(warning) << "Pen input requires Windows 10 1809 or later"sv;
      return;
    }

    // If there's not already a virtual pen device, create one now
    if (!raw->pen) {
      if (pen.eventType != LI_TOUCH_EVENT_CANCEL_ALL) {
        BOOST_LOG(info) << "Creating virtual pen input device"sv;
        raw->pen = raw->global->fnCreateSyntheticPointerDevice(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
        if (!raw->pen) {
          auto err = GetLastError();
          BOOST_LOG(warning) << "Failed to create virtual pen device: "sv << err;
          return;
        }
      } else {
        // No need to cancel anything if we had no pen input device
        return;
      }
    }

    // Cancel pen repeat callbacks
    if (raw->penRepeatTask) {
      task_pool.cancel(raw->penRepeatTask);
      raw->penRepeatTask = nullptr;
    }

    raw->penInfo.type = PT_PEN;

    auto &penInfo = raw->penInfo.penInfo;
    penInfo.pointerInfo.pointerType = PT_PEN;
    penInfo.pointerInfo.pointerId = 0;

    // Populate shared pointer info fields
    populate_common_pointer_info(penInfo.pointerInfo, touch_port, pen.eventType, pen_x, pen_y);

    // Windows only supports a single pen button, so send all buttons as the barrel button
    if (pen.penButtons) {
      penInfo.penFlags |= PEN_FLAG_BARREL;
    } else {
      penInfo.penFlags &= ~PEN_FLAG_BARREL;
    }

    switch (pen.toolType) {
      default:
      case LI_TOOL_TYPE_PEN:
        penInfo.penFlags &= ~PEN_FLAG_ERASER;
        break;
      case LI_TOOL_TYPE_ERASER:
        penInfo.penFlags |= PEN_FLAG_ERASER;
        break;
      case LI_TOOL_TYPE_UNKNOWN:
        // Leave tool flags alone
        break;
    }

    penInfo.penMask = PEN_MASK_NONE;

    // Windows doesn't support hover distance, so only pass pressure/distance when the pointer is in contact
    if ((penInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) && pen_pressure != 0.0f) {
      penInfo.penMask |= PEN_MASK_PRESSURE;

      // Convert the 0.0f..1.0f float to the 0..1024 range that Windows uses
      penInfo.pressure = (UINT32) (pen_pressure * 1024);
    } else {
      // The default pen pressure is 0
      penInfo.pressure = 0;
    }

    if (pen_rotation != LI_ROT_UNKNOWN) {
      penInfo.penMask |= PEN_MASK_ROTATION;
      penInfo.rotation = pen_rotation;
    } else {
      penInfo.rotation = 0;
    }

    // We require rotation and tilt to perform the conversion to X and Y tilt angles
    if (pen_tilt != LI_TILT_UNKNOWN && pen_rotation != LI_ROT_UNKNOWN) {
      auto rotationRads = pen_rotation * (M_PI / 180.f);
      auto tiltRads = pen_tilt * (M_PI / 180.f);
      auto r = std::sin(tiltRads);
      auto z = std::cos(tiltRads);

      // Convert polar coordinates into X and Y tilt angles
      penInfo.penMask |= PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
      penInfo.tiltX = (INT32) (std::atan2(std::sin(-rotationRads) * r, z) * 180.f / M_PI);
      penInfo.tiltY = (INT32) (std::atan2(std::cos(-rotationRads) * r, z) * 180.f / M_PI);
    } else {
      penInfo.tiltX = 0;
      penInfo.tiltY = 0;
    }

    if (!inject_synthetic_pointer_input(raw->global, raw->pen, &raw->penInfo, 1)) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to inject virtual pen input: "sv << err;
      return;
    }

    // Clear pointer flags that should only remain set for one frame
    penInfo.pointerInfo.pointerFlags &= ~EDGE_TRIGGERED_POINTER_FLAGS;

    // If we still have an active pen interaction, refresh the pen state periodically
    if (penInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE) {
      raw->penRepeatTask = task_pool.pushDelayed(repeat_pen, ISPI_REPEAT_INTERVAL, raw).task_id;
    }
  }

  void unicode(input_t &input, char *utf8, int size) {
    if (!utf8 || size <= 0) {
      return;
    }
    // We can do no worse than one UTF-16 character per byte of UTF-8
    std::vector<WCHAR> wide(size);

    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, size, wide.data(), size);
    if (chars <= 0) {
      return;
    }

    // Send all key down events
    for (int i = 0; i < chars; i++) {
      INPUT input {};
      input.type = INPUT_KEYBOARD;
      input.ki.wScan = wide[i];
      input.ki.dwFlags = KEYEVENTF_UNICODE;
      send_input(input);
    }

    // Send all key up events
    for (int i = 0; i < chars; i++) {
      INPUT input {};
      input.type = INPUT_KEYBOARD;
      input.ki.wScan = wide[i];
      input.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
      send_input(input);
    }
  }

  int alloc_gamepad(input_t &input, const gamepad_id_t &id, const gamepad_arrival_t &metadata, feedback_queue_t feedback_queue) {
    auto raw = (input_raw_t *) input.get();

    if (!raw || !raw->vigem) {
      return 0;
    }

    VIGEM_TARGET_TYPE selectedGamepadType;

    if (config::input.gamepad == "x360"sv) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be Xbox 360 controller (manual selection)"sv;
      selectedGamepadType = Xbox360Wired;
    } else if (config::input.gamepad == "ds4"sv) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be DualShock 4 controller (manual selection)"sv;
      selectedGamepadType = DualShock4Wired;
    } else if (metadata.type == LI_CTYPE_PS) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be DualShock 4 controller (auto-selected by client-reported type)"sv;
      selectedGamepadType = DualShock4Wired;
    } else if (metadata.type == LI_CTYPE_STEAM) {
      // §SC-HID：Steam Controller 走 VipleSCHid 虛擬裝置 (28DE:1302) 讓 Steam 識別，
      // 遊戲 input 透過 Steam Input 層取得（Steam 識別到 SC 後自動生效）。
      // 不建 ViGEm Xbox360——否則 Steam 會優先顯示 Xbox360 而非 Steam Controller。
      // all update paths guard on !gamepad.gp so null gp is safe.
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " is Steam Controller — skip ViGEm (VipleSCHid handles identity + Steam Input handles game input)"sv;
      return 0;
    } else if (metadata.type == LI_CTYPE_XBOX) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be Xbox 360 controller (auto-selected by client-reported type)"sv;
      selectedGamepadType = Xbox360Wired;
    } else if (config::input.motion_as_ds4 && (metadata.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO))) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be DualShock 4 controller (auto-selected by motion sensor presence)"sv;
      selectedGamepadType = DualShock4Wired;
    } else if (config::input.touchpad_as_ds4 && (metadata.capabilities & LI_CCAP_TOUCHPAD)) {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be DualShock 4 controller (auto-selected by touchpad presence)"sv;
      selectedGamepadType = DualShock4Wired;
    } else {
      BOOST_LOG(info) << "Gamepad " << id.globalIndex << " will be Xbox 360 controller (default)"sv;
      selectedGamepadType = Xbox360Wired;
    }

    if (selectedGamepadType == Xbox360Wired) {
      if (metadata.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO)) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " has motion sensors, but they are not usable when emulating an Xbox 360 controller"sv;
      }
      if (metadata.capabilities & LI_CCAP_TOUCHPAD) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " has a touchpad, but it is not usable when emulating an Xbox 360 controller"sv;
      }
      if (metadata.capabilities & LI_CCAP_RGB_LED) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " has an RGB LED, but it is not usable when emulating an Xbox 360 controller"sv;
      }
    } else if (selectedGamepadType == DualShock4Wired) {
      if (!(metadata.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO))) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " is emulating a DualShock 4 controller, but the client gamepad doesn't have motion sensors active"sv;
      }
      if (!(metadata.capabilities & LI_CCAP_TOUCHPAD)) {
        BOOST_LOG(warning) << "Gamepad " << id.globalIndex << " is emulating a DualShock 4 controller, but the client gamepad doesn't have a touchpad"sv;
      }
    }

    return raw->vigem->alloc_gamepad_internal(id, feedback_queue, selectedGamepadType);
  }

  void free_gamepad(input_t &input, int nr) {
    auto raw = (input_raw_t *) input.get();

    if (!raw || !raw->vigem) {
      return;
    }

    raw->vigem->free_target(nr);
  }

  /**
   * @brief Converts the standard button flags into X360 format.
   * @param gamepad_state The gamepad button/axis state sent from the client.
   * @return XUSB_BUTTON flags.
   */
  static XUSB_BUTTON x360_buttons(const gamepad_state_t &gamepad_state) {
    int buttons {};

    auto flags = gamepad_state.buttonFlags;
    if (flags & DPAD_UP) {
      buttons |= XUSB_GAMEPAD_DPAD_UP;
    }
    if (flags & DPAD_DOWN) {
      buttons |= XUSB_GAMEPAD_DPAD_DOWN;
    }
    if (flags & DPAD_LEFT) {
      buttons |= XUSB_GAMEPAD_DPAD_LEFT;
    }
    if (flags & DPAD_RIGHT) {
      buttons |= XUSB_GAMEPAD_DPAD_RIGHT;
    }
    if (flags & START) {
      buttons |= XUSB_GAMEPAD_START;
    }
    if (flags & BACK) {
      buttons |= XUSB_GAMEPAD_BACK;
    }
    if (flags & LEFT_STICK) {
      buttons |= XUSB_GAMEPAD_LEFT_THUMB;
    }
    if (flags & RIGHT_STICK) {
      buttons |= XUSB_GAMEPAD_RIGHT_THUMB;
    }
    if (flags & LEFT_BUTTON) {
      buttons |= XUSB_GAMEPAD_LEFT_SHOULDER;
    }
    if (flags & RIGHT_BUTTON) {
      buttons |= XUSB_GAMEPAD_RIGHT_SHOULDER;
    }
    if (flags & (HOME | MISC_BUTTON)) {
      buttons |= XUSB_GAMEPAD_GUIDE;
    }
    if (flags & A) {
      buttons |= XUSB_GAMEPAD_A;
    }
    if (flags & B) {
      buttons |= XUSB_GAMEPAD_B;
    }
    if (flags & X) {
      buttons |= XUSB_GAMEPAD_X;
    }
    if (flags & Y) {
      buttons |= XUSB_GAMEPAD_Y;
    }

    return (XUSB_BUTTON) buttons;
  }

  /**
   * @brief Updates the X360 input report with the provided gamepad state.
   * @param gamepad The gamepad to update.
   * @param gamepad_state The gamepad button/axis state sent from the client.
   */
  static void x360_update_state(gamepad_context_t &gamepad, const gamepad_state_t &gamepad_state) {
    auto &report = gamepad.report.x360;

    report.wButtons = x360_buttons(gamepad_state);
    report.bLeftTrigger = gamepad_state.lt;
    report.bRightTrigger = gamepad_state.rt;
    report.sThumbLX = gamepad_state.lsX;
    report.sThumbLY = gamepad_state.lsY;
    report.sThumbRX = gamepad_state.rsX;
    report.sThumbRY = gamepad_state.rsY;
  }

  static DS4_DPAD_DIRECTIONS ds4_dpad(const gamepad_state_t &gamepad_state) {
    auto flags = gamepad_state.buttonFlags;
    if (flags & DPAD_UP) {
      if (flags & DPAD_RIGHT) {
        return DS4_BUTTON_DPAD_NORTHEAST;
      } else if (flags & DPAD_LEFT) {
        return DS4_BUTTON_DPAD_NORTHWEST;
      } else {
        return DS4_BUTTON_DPAD_NORTH;
      }
    }

    else if (flags & DPAD_DOWN) {
      if (flags & DPAD_RIGHT) {
        return DS4_BUTTON_DPAD_SOUTHEAST;
      } else if (flags & DPAD_LEFT) {
        return DS4_BUTTON_DPAD_SOUTHWEST;
      } else {
        return DS4_BUTTON_DPAD_SOUTH;
      }
    }

    else if (flags & DPAD_RIGHT) {
      return DS4_BUTTON_DPAD_EAST;
    }

    else if (flags & DPAD_LEFT) {
      return DS4_BUTTON_DPAD_WEST;
    }

    return DS4_BUTTON_DPAD_NONE;
  }

  /**
   * @brief Converts the standard button flags into DS4 format.
   * @param gamepad_state The gamepad button/axis state sent from the client.
   * @return DS4_BUTTONS flags.
   */
  static DS4_BUTTONS ds4_buttons(const gamepad_state_t &gamepad_state) {
    int buttons {};

    auto flags = gamepad_state.buttonFlags;
    if (flags & LEFT_STICK) {
      buttons |= DS4_BUTTON_THUMB_LEFT;
    }
    if (flags & RIGHT_STICK) {
      buttons |= DS4_BUTTON_THUMB_RIGHT;
    }
    if (flags & LEFT_BUTTON) {
      buttons |= DS4_BUTTON_SHOULDER_LEFT;
    }
    if (flags & RIGHT_BUTTON) {
      buttons |= DS4_BUTTON_SHOULDER_RIGHT;
    }
    if (flags & START) {
      buttons |= DS4_BUTTON_OPTIONS;
    }
    if (flags & BACK) {
      buttons |= DS4_BUTTON_SHARE;
    }
    if (flags & A) {
      buttons |= DS4_BUTTON_CROSS;
    }
    if (flags & B) {
      buttons |= DS4_BUTTON_CIRCLE;
    }
    if (flags & X) {
      buttons |= DS4_BUTTON_SQUARE;
    }
    if (flags & Y) {
      buttons |= DS4_BUTTON_TRIANGLE;
    }

    if (gamepad_state.lt > 0) {
      buttons |= DS4_BUTTON_TRIGGER_LEFT;
    }
    if (gamepad_state.rt > 0) {
      buttons |= DS4_BUTTON_TRIGGER_RIGHT;
    }

    return (DS4_BUTTONS) buttons;
  }

  static DS4_SPECIAL_BUTTONS ds4_special_buttons(const gamepad_state_t &gamepad_state) {
    int buttons {};

    if (gamepad_state.buttonFlags & HOME) {
      buttons |= DS4_SPECIAL_BUTTON_PS;
    }

    // Allow either PS4/PS5 clickpad button or Xbox Series X share button to activate DS4 clickpad
    if (gamepad_state.buttonFlags & (TOUCHPAD_BUTTON | MISC_BUTTON)) {
      buttons |= DS4_SPECIAL_BUTTON_TOUCHPAD;
    }

    // Manual DS4 emulation: check if BACK button should also trigger DS4 touchpad click
    if (config::input.gamepad == "ds4"sv && config::input.ds4_back_as_touchpad_click && (gamepad_state.buttonFlags & BACK)) {
      buttons |= DS4_SPECIAL_BUTTON_TOUCHPAD;
    }

    return (DS4_SPECIAL_BUTTONS) buttons;
  }

  static std::uint8_t to_ds4_triggerX(std::int16_t v) {
    return (v + std::numeric_limits<std::uint16_t>::max() / 2 + 1) / 257;
  }

  static std::uint8_t to_ds4_triggerY(std::int16_t v) {
    auto new_v = -((std::numeric_limits<std::uint16_t>::max() / 2 + v - 1)) / 257;

    return new_v == 0 ? 0xFF : (std::uint8_t) new_v;
  }

  /**
   * @brief Updates the DS4 input report with the provided gamepad state.
   * @param gamepad The gamepad to update.
   * @param gamepad_state The gamepad button/axis state sent from the client.
   */
  static void ds4_update_state(gamepad_context_t &gamepad, const gamepad_state_t &gamepad_state) {
    auto &report = gamepad.report.ds4.Report;

    report.wButtons = static_cast<uint16_t>(ds4_buttons(gamepad_state)) | static_cast<uint16_t>(ds4_dpad(gamepad_state));
    report.bSpecial = ds4_special_buttons(gamepad_state);

    report.bTriggerL = gamepad_state.lt;
    report.bTriggerR = gamepad_state.rt;

    report.bThumbLX = to_ds4_triggerX(gamepad_state.lsX);
    report.bThumbLY = to_ds4_triggerY(gamepad_state.lsY);

    report.bThumbRX = to_ds4_triggerX(gamepad_state.rsX);
    report.bThumbRY = to_ds4_triggerY(gamepad_state.rsY);
  }

  /**
   * @brief Sends DS4 input with updated timestamps and repeats to keep timestamp updated.
   * @details Some applications require updated timestamps values to register DS4 input.
   * @param vigem The global ViGEm context object.
   * @param nr The global gamepad index.
   */
  void ds4_update_ts_and_send(vigem_t *vigem, int nr) {
    if (!vigem || nr < 0 || (size_t) nr >= vigem->gamepads.size()) {
      return;
    }

    auto &gamepad = vigem->gamepads[nr];

    // Cancel any pending updates. We will requeue one here when we're finished.
    if (gamepad.repeat_task) {
      task_pool.cancel(gamepad.repeat_task);
      gamepad.repeat_task = nullptr;
    }

    if (gamepad.gp && vigem_target_is_attached(gamepad.gp.get())) {
      auto now = std::chrono::steady_clock::now();
      auto delta_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - gamepad.last_report_ts);

      // Timestamp is reported in 5.333us units
      gamepad.report.ds4.Report.wTimestamp += (uint16_t) (delta_ns.count() / 5333);

      // Send the report to the virtual device
      auto status = vigem_target_ds4_update_ex(vigem->client.get(), gamepad.gp.get(), gamepad.report.ds4);
      if (!VIGEM_SUCCESS(status)) {
        BOOST_LOG(warning) << "Couldn't send gamepad input to ViGEm ["sv << util::hex(status).to_string_view() << ']';
        return;
      }

      // Repeat at least every 100ms to keep the 16-bit timestamp field from overflowing
      gamepad.last_report_ts = now;
      gamepad.repeat_task = task_pool.pushDelayed(ds4_update_ts_and_send, 100ms, vigem, nr).task_id;
    }
  }

  /**
   * @brief Updates virtual gamepad with the provided gamepad state.
   * @param input The input context.
   * @param nr The gamepad index to update.
   * @param gamepad_state The gamepad button/axis state sent from the client.
   */
  void gamepad_update(input_t &input, int nr, const gamepad_state_t &gamepad_state) {
    if (nr < 0) {
      return;
    }
    auto vigem = ((input_raw_t *) input.get())->vigem;

    // If there is no gamepad support
    if (!vigem) {
      return;
    }

    if ((size_t) nr >= vigem->gamepads.size()) {
      return;
    }

    auto &gamepad = vigem->gamepads[nr];
    if (!gamepad.gp) {
      return;
    }

    VIGEM_ERROR status;

    if (vigem_target_get_type(gamepad.gp.get()) == Xbox360Wired) {
      x360_update_state(gamepad, gamepad_state);
      status = vigem_target_x360_update(vigem->client.get(), gamepad.gp.get(), gamepad.report.x360);
      if (!VIGEM_SUCCESS(status)) {
        BOOST_LOG(warning) << "Couldn't send gamepad input to ViGEm ["sv << util::hex(status).to_string_view() << ']';
      }
    } else {
      ds4_update_state(gamepad, gamepad_state);
      ds4_update_ts_and_send(vigem, nr);
    }
  }

  /**
   * @brief Sends a gamepad touch event to the OS.
   * @param input The global input context.
   * @param touch The touch event.
   */
  void gamepad_touch(input_t &input, const gamepad_touch_t &touch) {
    auto vigem = ((input_raw_t *) input.get())->vigem;

    // If there is no gamepad support
    if (!vigem) {
      return;
    }

    if (touch.id.globalIndex >= vigem->gamepads.size()) {
      return;
    }

    auto &gamepad = vigem->gamepads[touch.id.globalIndex];
    if (!gamepad.gp) {
      return;
    }

    // Touch is only supported on DualShock 4 controllers
    if (vigem_target_get_type(gamepad.gp.get()) != DualShock4Wired) {
      return;
    }

    // §REVIEW-1215 R013：同類邊界檢查，NaN/Inf 的座標直接丟棄，避免 std::clamp／整數轉換 UB
    if (!std::isfinite(touch.x) || !std::isfinite(touch.y)) {
      BOOST_LOG(warning) << "Ignoring gamepad touch event with non-finite coordinates"sv;
      return;
    }

    auto &report = gamepad.report.ds4.Report;

    uint8_t pointerIndex;
    if (touch.eventType == LI_TOUCH_EVENT_DOWN) {
      // §REVIEW-1215 R013：同一 pointerId 重複 DOWN 時不可再配置第二個槽位，否則舊槽位 bit 永遠不會釋放
      if (gamepad.pointer_id_map.find(touch.pointerId) != gamepad.pointer_id_map.end()) {
        BOOST_LOG(warning) << "Pointer ID already down! Ignoring duplicate touch down event"sv;
        return;
      }
      if (gamepad.available_pointers & 0x1) {
        // Reserve pointer index 0 for this touch
        gamepad.pointer_id_map[touch.pointerId] = pointerIndex = 0;
        gamepad.available_pointers &= ~(1 << pointerIndex);

        // Set pointer 0 down
        report.sCurrentTouch.bIsUpTrackingNum1 &= ~0x80;
        report.sCurrentTouch.bIsUpTrackingNum1++;
      } else if (gamepad.available_pointers & 0x2) {
        // Reserve pointer index 1 for this touch
        gamepad.pointer_id_map[touch.pointerId] = pointerIndex = 1;
        gamepad.available_pointers &= ~(1 << pointerIndex);

        // Set pointer 1 down
        report.sCurrentTouch.bIsUpTrackingNum2 &= ~0x80;
        report.sCurrentTouch.bIsUpTrackingNum2++;
      } else {
        BOOST_LOG(warning) << "No more free pointer indices! Did the client miss an touch up event?"sv;
        return;
      }
    } else if (touch.eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
      // Raise both pointers
      report.sCurrentTouch.bIsUpTrackingNum1 |= 0x80;
      report.sCurrentTouch.bIsUpTrackingNum2 |= 0x80;

      // Remove all pointer index mappings
      gamepad.pointer_id_map.clear();

      // All pointers are now available
      gamepad.available_pointers = 0x3;
    } else {
      auto i = gamepad.pointer_id_map.find(touch.pointerId);
      if (i == gamepad.pointer_id_map.end()) {
        BOOST_LOG(warning) << "Pointer ID not found! Did the client miss a touch down event?"sv;
        return;
      }

      pointerIndex = (*i).second;

      if (touch.eventType == LI_TOUCH_EVENT_UP || touch.eventType == LI_TOUCH_EVENT_CANCEL) {
        // Remove the pointer index mapping
        gamepad.pointer_id_map.erase(i);

        // Set pointer up
        if (pointerIndex == 0) {
          report.sCurrentTouch.bIsUpTrackingNum1 |= 0x80;
        } else {
          report.sCurrentTouch.bIsUpTrackingNum2 |= 0x80;
        }

        // Free the pointer index
        gamepad.available_pointers |= (1 << pointerIndex);
      } else if (touch.eventType != LI_TOUCH_EVENT_MOVE) {
        BOOST_LOG(warning) << "Unsupported touch event for gamepad: "sv << (uint32_t) touch.eventType;
        return;
      }
    }

    // Touchpad is 1920x943 according to ViGEm
    float clamped_x = std::clamp(touch.x, 0.0f, 1.0f);
    float clamped_y = std::clamp(touch.y, 0.0f, 1.0f);
    uint16_t x = (uint16_t) std::lround(clamped_x * 1920.0f);
    uint16_t y = (uint16_t) std::lround(clamped_y * 943.0f);
    uint8_t touchData[] = {
      (uint8_t) (x & 0xFF),  // Low 8 bits of X
      (uint8_t) ((x >> 8 & 0x0F) | (y & 0x0F) << 4),  // High 4 bits of X and low 4 bits of Y
      (uint8_t) (y >> 4 & 0xFF)  // High 8 bits of Y
    };

    report.sCurrentTouch.bPacketCounter++;
    if (touch.eventType != LI_TOUCH_EVENT_CANCEL_ALL) {
      if (pointerIndex == 0) {
        memcpy(report.sCurrentTouch.bTouchData1, touchData, sizeof(touchData));
      } else {
        memcpy(report.sCurrentTouch.bTouchData2, touchData, sizeof(touchData));
      }
    }

    ds4_update_ts_and_send(vigem, touch.id.globalIndex);
  }

  /**
   * @brief Sends a gamepad motion event to the OS.
   * @param input The global input context.
   * @param motion The motion event.
   */
  void gamepad_motion(input_t &input, const gamepad_motion_t &motion) {
    auto vigem = ((input_raw_t *) input.get())->vigem;

    // If there is no gamepad support
    if (!vigem) {
      return;
    }

    if (motion.id.globalIndex >= vigem->gamepads.size()) {
      return;
    }

    auto &gamepad = vigem->gamepads[motion.id.globalIndex];
    if (!gamepad.gp) {
      return;
    }

    // Motion is only supported on DualShock 4 controllers
    if (vigem_target_get_type(gamepad.gp.get()) != DualShock4Wired) {
      return;
    }

    ds4_update_motion(gamepad, motion.motionType, motion.x, motion.y, motion.z);
    ds4_update_ts_and_send(vigem, motion.id.globalIndex);
  }

  /**
   * @brief Sends a gamepad battery event to the OS.
   * @param input The global input context.
   * @param battery The battery event.
   */
  void gamepad_battery(input_t &input, const gamepad_battery_t &battery) {
    auto vigem = ((input_raw_t *) input.get())->vigem;

    // If there is no gamepad support
    if (!vigem) {
      return;
    }

    if (battery.id.globalIndex >= vigem->gamepads.size()) {
      return;
    }

    auto &gamepad = vigem->gamepads[battery.id.globalIndex];
    if (!gamepad.gp) {
      return;
    }

    // Battery is only supported on DualShock 4 controllers
    if (vigem_target_get_type(gamepad.gp.get()) != DualShock4Wired) {
      return;
    }

    // For details on the report format of these battery level fields, see:
    // https://github.com/torvalds/linux/blob/946c6b59c56dc6e7d8364a8959cb36bf6d10bc37/drivers/hid/hid-playstation.c#L2305-L2314

    auto &report = gamepad.report.ds4.Report;

    // Update the battery state if it is known
    switch (battery.state) {
      case LI_BATTERY_STATE_CHARGING:
      case LI_BATTERY_STATE_DISCHARGING:
        if (battery.state == LI_BATTERY_STATE_CHARGING) {
          report.bBatteryLvlSpecial |= 0x10;  // Connected via USB
        } else {
          report.bBatteryLvlSpecial &= ~0x10;  // Not connected via USB
        }

        // If there was a special battery status set before, clear that and
        // initialize the battery level to 50%. It will be overwritten below
        // if the actual percentage is known.
        if ((report.bBatteryLvlSpecial & 0xF) > 0xA) {
          report.bBatteryLvlSpecial = (report.bBatteryLvlSpecial & ~0xF) | 0x5;
        }
        break;

      case LI_BATTERY_STATE_FULL:
        report.bBatteryLvlSpecial = 0x1B;  // USB + Battery Full
        report.bBatteryLvl = 0xFF;
        break;

      case LI_BATTERY_STATE_NOT_PRESENT:
      case LI_BATTERY_STATE_NOT_CHARGING:
        report.bBatteryLvlSpecial = 0x1F;  // USB + Charging Error
        break;

      default:
        break;
    }

    // Update the battery level if it is known
    if (battery.percentage != LI_BATTERY_PERCENTAGE_UNKNOWN) {
      report.bBatteryLvl = battery.percentage * 255 / 100;

      // Don't overwrite low nibble if there's a special status there (see above)
      if ((report.bBatteryLvlSpecial & 0x10) && (report.bBatteryLvlSpecial & 0xF) <= 0xA) {
        report.bBatteryLvlSpecial = (report.bBatteryLvlSpecial & ~0xF) | ((battery.percentage + 5) / 10);
      }
    }

    ds4_update_ts_and_send(vigem, battery.id.globalIndex);
  }

  void freeInput(void *p) {
    auto input = (input_raw_t *) p;

    delete input;
  }

  std::vector<supported_gamepad_t> &supported_gamepads(input_t *input) {
    if (!input) {
      static std::vector gps {
        supported_gamepad_t {"auto", true, ""},
        supported_gamepad_t {"x360", false, ""},
        supported_gamepad_t {"ds4", false, ""},
      };

      return gps;
    }

    auto vigem = ((input_raw_t *) input)->vigem;
    auto enabled = vigem != nullptr;
    auto reason = enabled ? "" : "gamepads.vigem-not-available";

    // ds4 == ps4
    static std::vector gps {
      supported_gamepad_t {"auto", true, reason},
      supported_gamepad_t {"x360", enabled, reason},
      supported_gamepad_t {"ds4", enabled, reason}
    };

    for (auto &[name, is_enabled, reason_disabled] : gps) {
      if (!is_enabled) {
        BOOST_LOG(warning) << "Gamepad " << name << " is disabled due to " << reason_disabled;
      }
    }

    return gps;
  }

  /**
   * @brief Returns the supported platform capabilities to advertise to the client.
   * @return Capability flags.
   */
  platform_caps::caps_t get_capabilities() {
    platform_caps::caps_t caps = 0;

    // We support controller touchpad input as long as we're not emulating X360
    if (config::input.gamepad != "x360"sv) {
      caps |= platform_caps::controller_touch;
    }

    // We support pen and touch input on Win10 1809+
    if (GetProcAddress(GetModuleHandleA("user32.dll"), "CreateSyntheticPointerDevice") != nullptr) {
      if (config::input.native_pen_touch) {
        caps |= platform_caps::pen_touch;
      }
    } else {
      BOOST_LOG(warning) << "Touch input requires Windows 10 1809 or later"sv;
    }

    return caps;
  }
}  // namespace platf
