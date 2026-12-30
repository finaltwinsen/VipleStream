/**
 * @file src/input.h
 * @brief Declarations for gamepad, keyboard, and mouse input handling.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

// local includes
#include "platform/common.h"
#include "thread_safe.h"

namespace input {
  struct input_t;

  void print(void *input);
  void reset(std::shared_ptr<input_t> &input);
  /// @param via_fallback 這一則不是從 ENet 控制連線來的，是控制連線不通時的備援（QUIC 的輸入 flow）
  void passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data, bool via_fallback = false);

  /**
   * @brief §INPUT-RECONNECT-RELEASE（SV-R078）：這一場的控制連線換了一條。放開斷線前經舊連線按著的鍵、滑鼠鍵、手把與觸控
   *        ——client 在斷線期間放開的那幾則已經丟了，不放就一直按著（重現順序與規則在 held_inputs.h）。
   * @details 控制執行緒在處理新連線的第一則訊息之前呼叫；動作排進輸入佇列，之前的輸入處理完才做、之後的不受影響。
   */
  void release_lost_inputs(std::shared_ptr<input_t> &input);

  [[nodiscard]] std::unique_ptr<platf::deinit_t> init();

  bool probe_gamepads();

  std::shared_ptr<input_t> alloc(safe::mail_t mail);

  // §VR-PADMODE：VR 手把模式的虛擬 Xbox 360 手把（不屬於任何 client 手把；回饋送到這個 session 的佇列、
  // controllerNumber 用 15，client 沒有這支手把會略過）。都在 input 的 task pool 執行緒上執行，跟一般手把同一條序列。
  constexpr std::uint8_t VR_PAD_CONTROLLER_NUMBER = 15;
  /// @return 全域手把 id；< 0＝建立失敗（沒有 ViGEmBus、或手把數滿了）
  int vr_pad_alloc(const std::shared_ptr<input_t> &input);
  void vr_pad_update(int id, const platf::gamepad_state_t &state);
  void vr_pad_free(int id);

  struct touch_port_t: public platf::touch_port_t {
    int env_width;
    int env_height;

    // Offset x and y coordinates of the client
    float client_offsetX;
    float client_offsetY;

    float scalar_inv;
    float scalar_tpcoords;

    int env_logical_width;
    int env_logical_height;

    explicit operator bool() const {
      return width != 0 && height != 0 && env_width != 0 && env_height != 0;
    }
  };

  /**
   * @brief §CLIENT-CURSOR：登記「觀看端送來絕對滑鼠座標」的觀察者（在絕對座標轉成主機座標之後、注入之前呼叫）。
   * @details 座標是主機螢幕像素（touch_port 轉出來的 host-relative 座標四捨五入）。observer 空值＝不登記。
   *          只在場次開始時（輸入處理開始前）設定一次，之後輸入執行緒讀。
   */
  void set_client_cursor_absolute_observer(std::shared_ptr<input_t> &input, std::function<void(int, int)> observer);

  /**
   * @brief §CLIENT-CURSOR：client_to_touchport 的反算——主機螢幕像素座標轉回「串流畫面內」的比例（0..65535）。
   * @details 黑邊位移（client_offset 與 offset）在反算裡加回來，與 client_to_touchport 互為反函式，不另外發明一份換算。
   *          touch_port 還沒到位（第一筆絕對座標還沒處理過）時回空的。
   */
  std::optional<std::pair<std::uint16_t, std::uint16_t>> host_point_to_stream_position(std::shared_ptr<input_t> &input, int host_x, int host_y);

  /**
   * @brief Scale the ellipse axes according to the provided size.
   * @param val The major and minor axis pair.
   * @param rotation The rotation value from the touch/pen event.
   * @param scalar The scalar cartesian coordinate pair.
   * @return The major and minor axis pair.
   */
  std::pair<float, float> scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar);
}  // namespace input
