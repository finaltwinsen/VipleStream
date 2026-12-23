// 主機一時收不下時的輸入順序：文字慢慢送、放開一定送到（docs/specs/browser_streaming.md §5.3）
#include "check.h"
#include "input_queue.h"

#include <format>
#include <string>
#include <utility>
#include <vector>

using namespace gw;

namespace {
  using kind_e = input_event_t::kind_e;

  /// 照 common-c 的樣子：佇列 150 筆，滿了就不收；一段文字要先等 50 毫秒才處理
  struct host_t {
    size_t room {150};
    std::vector<std::pair<uint64_t, std::string>> queue;  ///< 現在排著的
    std::string got;  ///< 依序處理過的
    uint64_t busy_until {};
    size_t most {};
    bool open {true};

    static std::string name(const input_event_t &e) {
      switch (e.kind) {
        case kind_e::text:
          return e.text;
        case kind_e::key:
          return std::format("[{:x}{}]", e.id, e.down ? '+' : '-');
        case kind_e::button:
          return std::format("<{}{}>", e.id, e.down ? '+' : '-');
        case kind_e::position:
          return std::format("<{},{}>", e.px, e.py);
        case kind_e::pad:
          return std::format("<pad{}:{:x},{}>", e.id, e.pad.buttons, e.pad.lx);
        case kind_e::wheel:
          return std::format("<w{}>", e.dy);
        case kind_e::touch:
          return std::format("<t{}:{}:{:.1f}>", static_cast<int>(e.action), e.id, e.x);
        default:
          return "<?>";
      }
    }

    bool take(const input_event_t &e) {
      if (!open || queue.size() >= room) {
        return false;
      }
      queue.emplace_back(e.kind == kind_e::text ? 55 : 0, name(e));
      most = std::max(most, queue.size());
      return true;
    }

    void run(uint64_t now) {
      while (!queue.empty() && now >= busy_until) {
        if (queue.front().first) {
          busy_until = now + std::exchange(queue.front().first, 0);
          continue;
        }
        got += queue.front().second;
        queue.erase(queue.begin());
      }
    }
  };

  struct rig_t {
    host_t host;
    input_queue_t q {[this](const input_event_t &e) {
      return host.take(e);
    }};
    uint64_t now {1000};

    void run(uint64_t ms) {
      for (const auto end = now + ms; now < end; now += 10) {
        host.run(now);
        if (!q.empty()) {
          q.pump(now);
        }
      }
      host.run(now);
    }

    void key(uint16_t vk, bool down) {
      q.push({.kind = kind_e::key, .id = vk, .down = down}, now);
    }

    void button(uint8_t b, bool down) {
      q.push({.kind = kind_e::button, .id = b, .down = down}, now);
    }

    void pad(uint32_t buttons, int16_t lx) {
      input_event_t e {.kind = kind_e::pad};
      e.pad.buttons = buttons;
      e.pad.lx = lx;
      q.push(std::move(e), now);
    }

    std::string take() {
      return std::exchange(host.got, {});
    }
  };
}  // namespace

int main() {
  {  // 沒有東西在等：當場送
    rig_t r;
    r.key(0x41, true);
    r.key(0x41, false);
    r.q.text(1, "hi", r.now);
    CHECK(r.q.empty());
    r.run(100);
    CHECK(r.take() == "[41+][41-]hi");
  }
  {  // 很多行（含空行）：一個字都不掉、每個 Enter 都有放開，主機的佇列也不會滿
    rig_t r;
    std::string text;
    std::string want;
    for (int i = 0; i < 400; ++i) {
      if (i % 5 != 3) {
        text += std::format("line{}", i);
        want += std::format("line{}", i);
      }
      text += i % 2 ? "\r\n" : "\n";
      want += "[d+][d-]";
    }
    for (size_t at = 0; at < text.size(); at += 1000) {  // 頁面一段最多 1000 字元，換行可能被切開
      CHECK(r.q.text(1, std::string_view {text}.substr(at, 1000), r.now));
    }
    r.run(60000);
    CHECK(r.q.empty());
    CHECK(r.take() == want);
    CHECK(r.host.most < 10);
  }
  {  // 換行切在兩則之間只算一次；再來一個換行就是另一次
    rig_t r;
    for (const char *part : {"a\r", "\n", "\n", "b\r", "\nc"}) {
      r.q.text(1, part, r.now);
    }
    r.run(1000);
    CHECK(r.take() == "a[d+][d-][d+][d-]b[d+][d-]c");
  }
  {  // 文字還在送的時候：滑鼠與手把不等它；之前按著的鍵馬上放得開；之後按的鍵排在後面，順序不變
    rig_t r;
    r.key(0x57, true);
    r.key(0xA2, true);
    r.run(10);
    CHECK(r.take() == "[57+][a2+]");
    r.q.text(1, "one\ntwo\nthree", r.now);
    r.key(0x57, false);
    r.key(0xA2, false);
    r.button(1, true);
    r.button(1, false);
    r.pad(0x1000, 5);
    r.key(0xA2, true);
    r.key(0x53, true);
    r.key(0x53, true);  // 自動重複
    r.key(0x53, false);
    r.key(0xA2, false);
    r.run(60);
    CHECK(r.take() == "one[d+][d-][57-][a2-]<1+><1-><pad0:1000,5>");
    r.run(1000);
    CHECK(r.take() == "two[d+][d-]three[a2+][53+][53-][a2-]");
    CHECK(r.q.empty());
  }
  {  // 斷線：還沒送的不送了，但已經按下的 Enter 要放開；別的連線的不受影響
    rig_t r;
    r.host.room = 2;
    r.q.text(1, "a\nb\nc", r.now);
    CHECK(!r.q.empty());
    r.q.text(2, "x", r.now);
    r.q.cancel_text(1);
    r.run(1000);
    CHECK(r.take() == "a[d+][d-]x");
    r.q.text(1, "a\nb\nc", r.now);
    r.q.clear();
    CHECK(r.q.empty());
  }
  {  // 主機完全不收：放開與最後的狀態留著，中間的過程併起來，不會無限長
    rig_t r;
    r.host.open = false;
    r.key(0x41, true);
    r.button(1, true);
    for (int i = 0; i < 20000; ++i) {
      r.key(0x41, true);
      r.pad(i & 1, static_cast<int16_t>(i));
      input_event_t e {.kind = kind_e::position};
      e.px = static_cast<uint16_t>(i);
      r.q.push(std::move(e), r.now);
      input_event_t w {.kind = kind_e::wheel};
      w.dy = 1;
      r.q.push(std::move(w), r.now);
    }
    r.key(0x41, false);
    r.button(1, false);
    r.pad(0, 0);
    r.host.open = true;
    r.host.room = 100000;
    r.run(100);
    const auto got = r.take();
    CHECK(r.q.empty());
    CHECK(r.host.most <= input_queue_t::max_events + 3);
    CHECK(got.starts_with("[41+]<1+>") && got.find("[41-]") != std::string::npos && got.find("<1->") != std::string::npos);
    CHECK(got.rfind("<pad0:") == got.rfind("<pad0:0,0>"));
  }
  {  // 觸控：移動併起來，按下的位置不變
    rig_t r;
    r.host.open = false;
    const auto touch = [&](touch_e a, float x) {
      input_event_t e {.kind = kind_e::touch, .id = 7};
      e.action = a;
      e.x = x;
      r.q.push(std::move(e), r.now);
    };
    touch(touch_e::down, 0.1f);
    touch(touch_e::move, 0.2f);
    touch(touch_e::move, 0.3f);
    touch(touch_e::up, 0.3f);
    r.host.open = true;
    r.run(20);
    CHECK(r.take() == "<t1:7:0.1><t3:7:0.3><t2:7:0.3>");
  }
  {  // 上限
    rig_t r;
    r.host.open = false;
    const std::string big(600 * 1024, 'x');
    CHECK(r.q.text(1, big, r.now));
    CHECK(!r.q.text(1, big, r.now));
    r.q.cancel_text(1);
    CHECK(r.q.text(1, big, r.now));
  }
  return report("input_queue");
}
