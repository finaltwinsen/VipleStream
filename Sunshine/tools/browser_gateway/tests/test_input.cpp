// 二進位輸入：長度與範圍、按住狀態、多個連線合併、手把編號（docs/specs/browser_streaming.md §5.3）
#include "check.h"
#include "input.h"

#include <format>
#include <string>
#include <vector>

using namespace gw;

namespace {
  struct recorder_t: input_sink_t {
    std::vector<std::string> log;
    int cancelled {};
    uint32_t touched {};

    std::string take() {
      std::string s;
      for (const auto &l : log) {
        s += (s.empty() ? "" : " ") + l;
      }
      log.clear();
      return s;
    }

    void mouse_move(int16_t x, int16_t y) override {
      log.push_back(std::format("rel:{},{}", x, y));
    }

    void mouse_position(uint16_t x, uint16_t y) override {
      log.push_back(std::format("abs:{},{}", x, y));
    }

    void mouse_button(uint8_t b, bool d) override {
      log.push_back(std::format("btn{}{}", b, d ? '+' : '-'));
    }

    void scroll(int16_t dy, int16_t dx) override {
      log.push_back(std::format("wheel:{},{}", dy, dx));
    }

    void key(uint16_t vk, bool d, uint8_t m) override {
      log.push_back(std::format("key{:x}{}{}", vk, d ? '+' : '-', m));
    }

    void touch(touch_e e, uint32_t id, float x, float y, float) override {
      touched = id;
      log.push_back(std::format("touch{}:{}:{:.1f},{:.1f}", static_cast<int>(e), id, x, y));
    }

    void pad_arrival(uint8_t s, uint16_t m, uint8_t t, bool r) override {
      log.push_back(std::format("arrive{}/{}:{}{}", s, m, t, r ? "r" : ""));
    }

    void pad_state(uint8_t s, uint16_t m, const pad_state_t &p) override {
      log.push_back(std::format("pad{}/{}:{:x}", s, m, p.buttons));
    }

    void cancel_text(int conn) override {
      cancelled = conn;
    }

    void text(int, std::string_view t) override {
      log.push_back(std::format("text{}", t.size()));
    }
  };

  using msg = std::vector<uint8_t>;

  msg pad(uint8_t index, uint8_t mask, uint32_t buttons) {
    msg m(17);
    m[0] = 0x16;
    m[1] = index;
    m[2] = mask;
    for (int i = 0; i < 4; ++i) {
      m[3 + i] = static_cast<uint8_t>(buttons >> (8 * i));
    }
    return m;
  }
}  // namespace

int main() {
  recorder_t r;
  input_hub_t h {r};
  h.set_active(true);

  // 內容
  CHECK(h.handle(1, msg {0x10, 0xFF, 0xFF, 5, 0}));
  CHECK(r.take() == "rel:-1,5");
  CHECK(h.handle(1, msg {0x11, 0xFF, 0xFF, 0, 1}));
  CHECK(r.take() == "abs:65535,256");
  CHECK(h.handle(1, msg {0x13, 120, 0, 0x88, 0xFF}));
  CHECK(r.take() == "wheel:120,-120");

  // 長度與範圍
  CHECK(!h.handle(1, msg {}));
  CHECK(!h.handle(1, msg {0x10, 0, 0, 0}));
  CHECK(!h.handle(1, msg {0x10, 0, 0, 0, 0, 0}));
  CHECK(!h.handle(1, msg {0x19}));
  CHECK(!h.handle(1, msg {0x12, 0, 1}));
  CHECK(!h.handle(1, msg {0x12, 6, 1}));
  CHECK(!h.handle(1, msg {0x12, 1, 2}));
  CHECK(!h.handle(1, msg {0x14, 0, 0, 1, 0}));
  CHECK(!h.handle(1, msg {0x14, 0xFF, 0, 1, 0}));
  CHECK(!h.handle(1, msg {0x14, 0x41, 1, 1, 0}));
  CHECK(!h.handle(1, msg {0x14, 0x41, 0, 1, 16}));
  CHECK(!h.handle(1, msg {0x15, 6, 0, 0, 0, 0, 0, 0}));
  CHECK(!h.handle(1, pad(8, 0xFF, 0)));
  CHECK(!h.handle(1, pad(0, 1, 0x800)));
  CHECK(!h.handle(1, pad(0, 1, 0x80000000)));
  CHECK(!h.handle(1, msg {0x17, 0, 1, 4, 0}));
  CHECK(r.take().empty());

  // 放開：一般鍵先、修飾鍵後
  h.handle(1, msg {0x14, 0xA4, 0, 1, 4});
  h.handle(1, msg {0x14, 0x09, 0, 1, 4});
  h.handle(1, msg {0x12, 1, 1});
  h.handle(1, msg {0x15, 1, 3, 0xFF, 0xFF, 0, 0, 255});
  CHECK(r.take() == "keya4+4 key9+4 btn1+ touch1:3:1.0,0.0");
  h.handle(1, msg {0x18});
  CHECK(r.take() == "key9-0 keya4-0 btn1- touch4:3:0.0,0.0");
  h.handle(1, msg {0x18});
  CHECK(r.take().empty());
  h.handle(1, msg {0x14, 0x41, 0, 0, 0});  // 沒按過的放開
  h.handle(1, msg {0x12, 1, 0});
  h.handle(1, msg {0x15, 2, 3, 0, 0, 0, 0, 0});
  CHECK(r.take().empty());

  // 兩個連線按同一顆：都放開才真的放開
  h.handle(1, msg {0x14, 0x41, 0, 1, 0});
  h.handle(2, msg {0x14, 0x41, 0, 1, 0});
  h.handle(1, msg {0x12, 3, 1});
  h.handle(2, msg {0x12, 3, 1});
  CHECK(r.take() == "key41+0 key41+0 btn3+");
  h.remove(1);
  CHECK(r.take().empty());
  h.remove(2);
  CHECK(r.take() == "key41-0 btn3-");

  // 手把：兩個連線的 0 號不相撞；斷線拔掉
  h.handle(3, msg {0x17, 0, 1, 2, 1});
  CHECK(r.take() == "arrive0/1:2r");
  h.handle(3, msg {0x17, 0, 1, 2, 1});  // 重報不重接
  CHECK(r.take().empty());
  h.handle(4, pad(0, 1, 0x1000));  // 沒報接上就送
  CHECK(r.take() == "arrive1/3:0 pad1/3:1000");
  h.handle(4, pad(0, 1, 0x1000));  // 沒變不送
  CHECK(r.take().empty());
  CHECK(h.pad_owner(1) && h.pad_owner(1)->conn == 4 && h.pad_owner(1)->pad == 0);
  CHECK(!h.pad_owner(2) && !h.pad_owner(200));
  h.handle(4, msg {0x18});  // 失焦：歸零但不拔
  CHECK(r.take() == "pad1/3:0");
  h.remove(3);
  CHECK(r.take() == "pad0/2:0");
  h.handle(4, pad(0, 0, 0));  // 遮罩沒有自己＝拔掉
  CHECK(r.take() == "pad1/0:0");

  // 沒有場次時：輸入不送，手把記著，下一場補報
  h.handle(4, msg {0x17, 1, 2, 1, 0});
  r.take();
  h.set_active(false);
  h.handle(4, msg {0x14, 0x41, 0, 1, 0});
  h.text(4, "abc");
  CHECK(r.take().empty());
  h.set_active(true);
  CHECK(r.take() == "arrive0/1:1");
  h.text(4, "abc");
  CHECK(r.take() == "text3");

  // 觸控：兩個連線的手指編號不同，超過十指忽略
  h.remove(4);
  r.take();
  for (uint8_t i = 0; i < 12; ++i) {
    h.handle(5, msg {0x15, 1, i, 0, 0, 0, 0, 0});
  }
  CHECK(r.log.size() == 10);
  r.take();
  h.handle(6, msg {0x15, 1, 0, 0, 0, 0, 0, 0});
  const auto other = r.take();
  h.handle(5, msg {0x15, 5, 0, 0, 0, 0, 0, 0});
  CHECK(r.log.size() == 10);
  CHECK(r.take().find(other.substr(7)) == std::string::npos);
  // WebRTC 接通的前後，按下走 WebSocket、放開走 WebRTC：先到的放開不可以讓晚到的按下卡住
  h.set_active(false);
  h.set_active(true);
  r.take();
  const auto ws = via_e::ws;
  const auto rtc = via_e::rtc;
  const msg w_down {0x14, 0x57, 0, 1, 0};
  const msg w_up {0x14, 0x57, 0, 0, 0};
  h.handle(7, w_up, rtc, 1000);
  h.handle(7, msg {0x12, 1, 0}, rtc, 1000);
  h.handle(7, msg {0x15, 2, 3, 0, 0, 0, 0, 0}, rtc, 1000);
  h.handle(7, w_down, ws, 1100);
  h.handle(7, w_down, ws, 1130);  // 自動重複也可能晚到
  h.handle(7, msg {0x12, 1, 1}, ws, 1100);
  h.handle(7, msg {0x15, 1, 3, 0, 0, 0, 0, 0}, ws, 1100);
  CHECK(r.take() == std::format("key57+0 key57-0 btn1+ btn1- touch1:{0}:0.0,0.0 touch2:{0}:0.0,0.0", r.touched));
  h.handle(7, w_down, rtc, 1200);  // 又按了一次：WebSocket 上晚到的舊放開不算
  h.handle(7, w_up, ws, 1210);
  CHECK(r.take() == "key57+0");
  h.handle(7, w_down, ws, 1220);
  CHECK(r.take().empty());
  h.handle(7, w_up, rtc, 1300);
  CHECK(r.take() == "key57-0");
  h.handle(7, w_down, ws, 1310);  // 那次按下早就給過了
  CHECK(r.take().empty());
  h.handle(7, msg {0x14, 0x41, 0, 1, 0}, ws, 1320);  // 沒在 WebRTC 上出現過的照常
  h.handle(7, msg {0x14, 0x41, 0, 0, 0}, rtc, 1330);
  CHECK(r.take() == "key41+0 key41-0");
  h.handle(7, pad(0, 1, 0x1000), rtc, 1400);
  h.handle(7, pad(0, 1, 0x2000), ws, 1410);  // 舊的狀態不可以蓋掉新的
  CHECK(r.take() == "arrive0/1:0 pad0/1:1000");
  h.handle(7, msg {0x18}, rtc, 1500);
  CHECK(r.take() == "pad0/1:0");
  h.handle(7, msg {0x14, 0x42, 0, 1, 0}, ws, 1510);  // 全部放開之後才到的按下
  CHECK(r.take() == "key42+0 key42-0");
  h.handle(7, w_down, ws, 1000 + input_hub_t::change_ms + 1);  // 過了一陣子就照常
  CHECK(r.take() == "key57+0");
  h.handle(7, w_up, ws, 4100);
  r.take();
  h.channel_reset(7);  // 退回 WebSocket
  h.handle(7, w_down, ws, 4200);
  CHECK(r.take() == "key57+0");
  h.remove(7);
  CHECK(r.cancelled == 7);
  return report("input");
}
