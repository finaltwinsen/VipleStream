// §CLIENT-CURSOR：閘道這邊的 0x5516 形狀組裝、快取與轉發決定（local_cursor.h），加上 BGRA→RGBA 與 base64。
// 涵蓋：段落接續（重複、跳號、起點 0 重送）、形狀換到一半（換編號、同一編號換尺寸）、
// 頁面重連重送（detach 後 attach 再送一次、同一個 id 不重複送）、狀態去重（位置重送不算變化）、
// 超過 16 個形狀的淘汰，以及沒 attach 前到的形狀只進快取。
#include "check.h"
#include "local_cursor.h"
#include "util.h"

using namespace gw;

namespace {
  /// 一張 w×h 的形狀內容：每個像素的 B/G/R 用 seed 算，方便逐位元比對有沒有拼錯
  bytes_t pixels(uint16_t seed, uint16_t w, uint16_t h) {
    bytes_t out;
    for (uint32_t i = 0; i < static_cast<uint32_t>(w) * h; ++i) {
      out.push_back(static_cast<uint8_t>(seed + i));
      out.push_back(static_cast<uint8_t>(seed + 40 + i));
      out.push_back(static_cast<uint8_t>(seed + 80 + i));
      out.push_back(255);
    }
    return out;
  }

  /// 把一張形狀依序用 chunk_size 切成段落餵進去；最後一段組齊時回傳要送的形狀
  std::optional<client_cursor_shape_t> feed(local_cursor_t &lc, uint16_t id, uint16_t w, uint16_t h, uint16_t hx, uint16_t hy,
                                            const bytes_t &data, size_t chunk_size = 8) {
    std::optional<client_cursor_shape_t> done;
    for (size_t at = 0; at < data.size(); at += chunk_size) {
      const auto len = std::min(chunk_size, data.size() - at);
      auto got = lc.on_chunk({id, w, h, hx, hy, static_cast<uint32_t>(at), {data.begin() + static_cast<long>(at), data.begin() + static_cast<long>(at + len)}});
      if (got) {
        done = got;
      }
    }
    return done;
  }

  client_cursor_state_t state(client_cursor_e s, uint16_t id, uint16_t dw = 1920, uint16_t dh = 1080) {
    return {s, id, dw, dh};
  }
}  // namespace

int main() {
  // 組裝：依序切段、湊齊才回；段落重複與跳號不收、半成品保留等正確的段
  {
    local_cursor_t lc;
    lc.attach();
    const auto data = pixels(3, 4, 2);  // 32 位元組
    CHECK(!lc.on_chunk({5, 4, 2, 1, 0, 0, {data.begin(), data.begin() + 8}}));
    CHECK(!lc.on_chunk({5, 4, 2, 1, 0, 0, {data.begin(), data.begin() + 8}}));        // 同一段又來一次：從頭收，還是只有一段
    CHECK(!lc.on_chunk({5, 4, 2, 1, 0, 16, {data.begin() + 16, data.begin() + 24}}));  // 跳號（中間缺 8..16）：不收
    CHECK(!lc.on_chunk({5, 4, 2, 1, 0, 8, {data.begin() + 8, data.begin() + 16}}));    // 補上缺的那段
    CHECK(!lc.on_chunk({5, 4, 2, 1, 0, 16, {data.begin() + 16, data.begin() + 24}}));  // 還差最後一段
    const auto done = lc.on_chunk({5, 4, 2, 1, 0, 24, {data.begin() + 24, data.begin() + 32}});
    CHECK(done && done->id == 5 && done->w == 4 && done->h == 2 && done->hx == 1 && done->hy == 0 && done->bgra == data);
    // 同一場同一個 id 只送一次：段落再送一遍，快取裡已經有，不重送
    CHECK(!feed(lc, 5, 4, 2, 1, 0, data));
  }

  // 形狀換到一半：換編號把半成品丟掉，舊的那張永遠不會拼起來；起點 0 又來一次是整張從頭重送
  {
    local_cursor_t lc;
    lc.attach();
    const auto a = pixels(10, 4, 2);
    const auto b = pixels(90, 2, 2);
    CHECK(!lc.on_chunk({1, 4, 2, 0, 0, 0, {a.begin(), a.begin() + 8}}));  // 第一張只送了四分之一
    CHECK(!lc.on_chunk({2, 2, 2, 1, 1, 0, {b.begin(), b.begin() + 8}}));  // 換編號：第一張的半成品作廢
    const auto done_b = lc.on_chunk({2, 2, 2, 1, 1, 8, {b.begin() + 8, b.begin() + 16}});
    CHECK(done_b && done_b->id == 2 && done_b->w == 2 && done_b->bgra == b);
    // 第一張剩下的段這時才到：半成品已經被丟掉、起點對不上，湊不齊
    CHECK(!lc.on_chunk({1, 4, 2, 0, 0, 8, {a.begin() + 8, a.begin() + 16}}));
    // 起點 0 又來一次（同編號）＝整張從頭重送：前面收的作廢，要再補齊四段才送
    CHECK(!lc.on_chunk({1, 4, 2, 0, 0, 0, {a.begin(), a.begin() + 8}}));
    CHECK(!lc.on_chunk({1, 4, 2, 0, 0, 0, {a.begin(), a.begin() + 8}}));
    CHECK(!lc.on_chunk({1, 4, 2, 0, 0, 8, {a.begin() + 8, a.begin() + 16}}));
    CHECK(!lc.on_chunk({1, 4, 2, 0, 0, 16, {a.begin() + 16, a.begin() + 24}}));
    const auto done_a = lc.on_chunk({1, 4, 2, 0, 0, 24, {a.begin() + 24, a.begin() + 32}});
    CHECK(done_a && done_a->bgra == a);
  }

  // 同一編號換了尺寸：整張作廢，下一張從頭收；範圍不合法的段落不弄壞半成品
  {
    local_cursor_t lc;
    lc.attach();
    const auto data = pixels(7, 4, 2);
    CHECK(!lc.on_chunk({3, 4, 2, 0, 0, 0, {data.begin(), data.begin() + 8}}));
    CHECK(!lc.on_chunk({3, 4, 2, 4, 0, 8, {data.begin() + 8, data.begin() + 16}}));  // hx==w 不合法：略過，半成品還在
    CHECK(!lc.on_chunk({3, 2, 2, 0, 0, 8, {data.begin() + 8, data.begin() + 16}}));  // 尺寸變了：整張作廢
    CHECK(!lc.on_chunk({3, 4, 2, 0, 0, 8, {data.begin() + 8, data.begin() + 16}}));   // 作廢後起點對不上：不收
    CHECK(feed(lc, 3, 4, 2, 0, 0, data).has_value());                                 // 從頭送一遍就好
    // 各種不合法的段落都不會組出形狀
    for (const auto &bad : {client_cursor_chunk_t {0, 4, 2, 0, 0, 0, {1, 2, 3, 4}},
                            client_cursor_chunk_t {9, 0, 2, 0, 0, 0, {1, 2, 3, 4}},
                            client_cursor_chunk_t {9, 129, 2, 0, 0, 0, {1, 2, 3, 4}},
                            client_cursor_chunk_t {9, 4, 2, 0, 2, 0, {1, 2, 3, 4}},
                            client_cursor_chunk_t {9, 4, 2, 0, 0, 32, {1, 2, 3, 4}},
                            client_cursor_chunk_t {9, 4, 2, 0, 0, 30, {1, 2, 3, 4, 5, 6}},
                            client_cursor_chunk_t {9, 4, 2, 0, 0, 0, {}},
                            client_cursor_chunk_t {9, 4, 2, 0, 0, 0, bytes_t(1025, 1)}}) {
      CHECK(!lc.on_chunk(bad));
    }
  }

  // attach 前到的形狀只進快取；attach 時全部重送，detach 後再 attach 又重送一次（頁面重新連上）
  {
    local_cursor_t lc;
    const auto data = pixels(21, 2, 2);
    CHECK(!feed(lc, 7, 2, 2, 0, 1, data));  // 還沒 attach：只進快取
    const auto first = lc.attach();
    CHECK(first.size() == 1 && first[0].id == 7 && first[0].bgra == data);
    CHECK(!feed(lc, 7, 2, 2, 0, 1, data));  // 這一頁已經送過，不重送
    lc.detach();
    const auto second = lc.attach();  // 新的一頁重連：重送
    CHECK(second.size() == 1 && second[0].id == 7 && second[0].bgra == data);
    lc.reset();  // 新的一場：全清光
    CHECK(lc.attach().empty());
    CHECK(!lc.latest_state());
  }

  // 狀態：內容沒變（主機的位置重送）不送；狀態或編號或主機螢幕大小變了才送；detach 後 attach 重送最新狀態
  {
    local_cursor_t lc;
    CHECK(!lc.on_state(state(client_cursor_e::free, 7)));  // 還沒 attach：只記住
    CHECK(lc.latest_state() && lc.latest_state()->id == 7);
    lc.attach();
    const auto again = lc.on_state(state(client_cursor_e::free, 7));  // attach 後的第一則照定義要送
    CHECK(again && again->state == client_cursor_e::free);
    CHECK(!lc.on_state(state(client_cursor_e::free, 7)));  // 位置重送（同狀態同編號）：不送
    const auto switched = lc.on_state(state(client_cursor_e::hidden, 7));
    CHECK(switched && switched->state == client_cursor_e::hidden);
    const auto reshaped = lc.on_state(state(client_cursor_e::free, 8));
    CHECK(reshaped && reshaped->id == 8);
    const auto resized = lc.on_state(state(client_cursor_e::free, 8, 2560, 1440));
    CHECK(resized && resized->display_w == 2560);  // 螢幕大小變了也要送（頁面縮放的依據）
    lc.detach();
    CHECK(!lc.on_state(state(client_cursor_e::captured, 8)));  // 離開期間只記住
    lc.attach();
    const auto resent = lc.on_state(*lc.latest_state());
    CHECK(resent && resent->state == client_cursor_e::captured);
  }

  // 超過 16 個形狀：最久的被淘汰（主機也用同一個規則，它判定被淘汰時會整張重送，那就再收）
  {
    local_cursor_t lc;
    lc.attach();
    for (uint16_t id = 1; id <= 17; ++id) {
      const auto data = pixels(static_cast<uint16_t>(id), 2, 2);
      const auto done = feed(lc, id, 2, 2, 0, 0, data);
      CHECK(done && done->id == id);
    }
    lc.detach();
    const auto shapes = lc.attach();
    CHECK(shapes.size() == 16 && shapes.front().id == 2 && shapes.back().id == 17);  // 1 被淘汰了
    // 主機把淘汰掉的 1 重新送一遍：快取裡沒有了就重新收，這一頁名單裡也淘汰了（只留最近 16 個），照送
    const auto again = feed(lc, 1, 2, 2, 0, 0, pixels(1, 2, 2));
    CHECK(again && again->id == 1);
  }

  // 狀態引用形狀算用過：名單順序它會跟著最新狀態走（先送 1..16，再引用 1 號而後 17 號進來，淘汰的應是 2 號那邊）
  {
    local_cursor_t lc;
    lc.attach();
    for (uint16_t id = 1; id <= 16; ++id) {
      CHECK(feed(lc, id, 2, 2, 0, 0, pixels(id, 2, 2)));
    }
    CHECK(lc.on_state(state(client_cursor_e::free, 1)));  // 引用 1 號：它變成最近用過的
    CHECK(feed(lc, 17, 2, 2, 0, 0, pixels(17, 2, 2)));     // 第 17 個進來，淘汰名單最舊的 2 號（1 號被引用過，留得下來）
    lc.detach();
    const auto shapes = lc.attach();
    CHECK(shapes.size() == 16);
    bool has1 = false;
    bool has2 = false;
    for (const auto &s : shapes) {
      has1 |= s.id == 1;
      has2 |= s.id == 2;
    }
    CHECK(has1 && !has2);
  }

  // BGRA→RGBA 與 base64
  {
    const bytes_t bgra {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK((bgra_to_rgba(bgra) == bytes_t {3, 2, 1, 4, 7, 6, 5, 8}));
    CHECK(bgra_to_rgba({}).empty());
    CHECK((bgra_to_rgba(bytes_t {1, 2, 3})).empty());  // 不足一整個像素的尾巴丟掉
    CHECK(base64_encode({}).empty());
    CHECK(base64_encode(bytes_t {'f'}) == "Zg==");
    CHECK(base64_encode(bytes_t {'f', 'o'}) == "Zm8=");
    CHECK(base64_encode(bytes_t {'f', 'o', 'o'}) == "Zm9v");
    CHECK(base64_encode(bytes_t {'f', 'o', 'o', 'b'}) == "Zm9vYg==");
    CHECK(base64_encode(bytes_t {0, 255, 128}) == "AP+A");
    CHECK(std::string(client_cursor_name(client_cursor_e::free)) == "free");
    CHECK(std::string(client_cursor_name(client_cursor_e::hidden)) == "hidden");
    CHECK(std::string(client_cursor_name(client_cursor_e::captured)) == "captured");
    CHECK(std::string(client_cursor_name(client_cursor_e::unknown)) == "unknown");
  }

  // 游標誰畫：頁面說 off（影像裡不要畫）就是觀看端畫，不可反相；相同的不重送
  {
    cursor_draw_t draw;
    CHECK(draw.page(true) == std::optional<bool> {true});
    CHECK(!draw.page(true));
    CHECK(draw.page(false) == std::optional<bool> {false});
    CHECK(!draw.want(false));
    draw.reset();
    CHECK(draw.want(false) == std::optional<bool> {false});
    CHECK(draw.page(true) == std::optional<bool> {true});
  }
  return report("local_cursor");
}
