/**
 * @file test_audio_pack.cpp
 * @brief §AUDIO-RTP 聲音封包：夾帶哪幾包、什麼時候不可以帶、要帶幾包，以及連續掉幾包時補得回多少。
 */
#include "audio_pack.h"
#include "check.h"

#include <random>
#include <set>

using namespace gw;

namespace {
  bytes_t packet(uint16_t seq, size_t size = 120, uint8_t type = 2) {
    bytes_t b(audio_header_size + size, static_cast<uint8_t>(seq));
    b[0] = type;
    b[1] = audio_clock_flag;
    b[2] = static_cast<uint8_t>(seq);
    b[3] = static_cast<uint8_t>(seq >> 8);
    return b;
  }

  struct old_t {
    int back;
    int ago;
    size_t size;
    uint8_t first;
  };

  /// 跟 protocol.js 的 parseAudio 同一套規則
  std::vector<old_t> olds(const bytes_t &b, size_t *body = nullptr) {
    const size_t count = b[1] >> 4;
    size_t at = audio_header_size + count * 4;
    std::vector<old_t> out;
    for (size_t i = 0; i < count; ++i) {
      const auto *p = &b[audio_header_size + i * 4];
      const size_t size = p[0] | p[1] << 8;
      out.push_back({p[2], p[3], size, b[at]});
      at += size;
    }
    if (body) {
      *body = b.size() - at;
    }
    return out;
  }

  void test_format() {
    audio_pack_t pack;
    const auto alone = pack.pack(packet(65530), 0, 1000);
    CHECK(alone == packet(65530));  // 沒帶的跟以前的格式一模一樣
    bytes_t b;
    for (int i = 1; i <= 10; ++i) {
      b = pack.pack(packet(static_cast<uint16_t>(65530 + i)), 3, 1000 + i * 10);
    }
    size_t body = 0;
    const auto with = olds(b, &body);
    CHECK(body == 120u);
    CHECK(with.size() == 3u);
    CHECK((b[1] & 0x0F) == audio_clock_flag);
    const int offsets[] {3, 8, 1};
    for (size_t i = 0; i < with.size(); ++i) {
      CHECK(with[i].back == offsets[i]);
      CHECK(with[i].ago == offsets[i] * 10);
      CHECK(with[i].size == 120u);
      CHECK(with[i].first == static_cast<uint8_t>(65540 - offsets[i]));  // 序號繞回也找得到
    }
  }

  void test_not_carried() {
    audio_pack_t pack;
    const auto carried = [&](uint16_t seq, uint64_t at, size_t size = 120, uint8_t type = 2) {
      return olds(pack.pack(packet(seq, size, type), 1, at)).size();
    };
    CHECK(carried(1, 1000) == 0);
    CHECK(carried(2, 1010) == 0);
    CHECK(carried(4, 1500) == 0);  // 主機停過聲音：第 1 包早就放過了
    CHECK(carried(6, 1510) == 0);  // 主機那一段掉了第 3、5 包，不可以把別的當成它
    CHECK(carried(7, 1520) == 1);
    CHECK(carried(9, 1530, 496, 4) == 0);  // 換成 ADPCM：舊的 Opus 用新的方式解不開
    CHECK(carried(12, 1540, 496, 4) == 1);
    for (uint16_t s = 13; s < 30; ++s) {
      const auto b = pack.pack(packet(s, 496, 4), 3, 1420 + s * 10);
      CHECK(b.size() <= audio_pack_t::max_payload);  // 太大會被切開，掉的機會反而加倍
      CHECK(s < 16 || olds(b).size() == 1);
    }
  }

  void test_spare() {
    audio_spare_t s;
    CHECK(s.count(0, 15000) == 1u);
    s.on_loss(1000, 9);
    CHECK(s.count(1000, 15000) == 1u);
    s.on_loss(1000, 20);
    CHECK(s.count(1000, 15000) == 2u);
    s.on_loss(2000, 120);
    CHECK(s.count(2000, 15000) == 3u);
    CHECK(s.count(2000, 1200) == 3u);
    CHECK(s.count(2000, 1000) == 2u);  // 影像只剩這麼多，不可以跟它搶
    CHECK(s.count(2000, 300) == 1u);
    CHECK(s.count(2000, 0) == 1u);
    s.on_loss(20000, 30);  // 時好時壞：不要每次好一下就收掉
    CHECK(s.count(31999, 15000) == 3u);
    CHECK(s.count(32000, 15000) == 2u);
    CHECK(s.count(50000, 15000) == 1u);
  }

  /// 掉 permille、平均一次連掉 run 包時，最後還是沒有的千分比
  int missing(size_t spare, double loss, double run) {
    std::mt19937 random {7};
    std::uniform_real_distribution<> u;
    audio_pack_t pack;
    std::set<int> have;
    constexpr int total = 20000;
    bool bad = false;
    for (int n = 0; n < total; ++n) {
      const auto b = pack.pack(packet(static_cast<uint16_t>(n)), spare, n * 10);
      if (bad) {
        bad = u(random) < 1 - 1 / run;
      }
      if (!bad) {
        bad = u(random) < loss / (run * (1 - loss));
      }
      if (bad) {
        continue;
      }
      have.insert(n);
      for (const auto &o : olds(b)) {
        have.insert(n - o.back);
      }
    }
    return static_cast<int>((total - have.size()) * 1000 / total);
  }

  void test_burst_loss() {
    for (const auto &[loss, run, most] : {std::tuple {0.05, 1.0, 1}, {0.1, 1.0, 1}, {0.2, 1.0, 5}, {0.1, 3.0, 10}, {0.2, 5.0, 45}}) {
      const int none = missing(0, loss, run);
      const int three = missing(3, loss, run);
      std::printf("loss %.0f%% x%.0f: missing %d -> %d (1 spare %d, 2 spare %d) permille\n", loss * 100, run, none, three, missing(1, loss, run), missing(2, loss, run));
      CHECK(none > loss * 800);
      CHECK(three <= most);
    }
  }
}  // namespace

int main() {
  test_format();
  test_not_carried();
  test_spare();
  test_burst_loss();
  return report("audio_pack");
}
