/**
 * @file tests/unit/test_srv_parser_fuzz.cpp
 * @brief 主機解析相關純邏輯的固定種子亂數測試（§MEDIA-RANGE-STREAM／§MEDIA-WORK-SLOTS／
 *        self_update.bad 紀錄／Steam content_log 狀態行／VR 啟動診斷格式）。
 *
 * 全部只依賴標準函式庫，從合法樣本做變異；固定種子，結果可重現，5 秒內跑完。
 */
#include <gtest/gtest.h>

#include <src/media_range_send.h>
#include <src/media_work_slots.h>
#include <src/self_update_policy.h>
#include <src/vr/vr_steam_relaunch.h>
#include <src/vr/vr_steam_update.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

  struct rng_t {
    std::uint64_t s = 0x9e3779b97f4a7c15ull;
    explicit rng_t(std::uint64_t seed): s(seed) {
    }
    std::uint64_t next() {
      s ^= s >> 12;
      s ^= s << 25;
      s ^= s >> 27;
      return s * 2685821657736338717ull;
    }
    std::size_t pick(std::size_t n) {
      return n == 0 ? 0 : static_cast<std::size_t>(next() % n);
    }
  };

  std::string mutate(const std::string &base, rng_t &r, int edits) {
    std::string out = base;
    static const char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ \t\r\n:,-._/\\\0\x7f\x80\xff";
    const std::size_t n = sizeof(alphabet) - 1;
    for (int i = 0; i < edits; i++) {
      const std::size_t op = r.pick(4);
      if (op == 0 && !out.empty()) {
        out.erase(r.pick(out.size()), 1);
      }
      else if (op == 1) {
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(r.pick(out.size() + 1)), alphabet[r.pick(n)]);
      }
      else if (op == 2 && !out.empty()) {
        out[r.pick(out.size())] = alphabet[r.pick(n)];
      }
      else {
        out.push_back(alphabet[r.pick(n)]);
      }
      if (out.size() > 512) {
        out.resize(512);
      }
    }
    return out;
  }

}  // namespace

// ── §MEDIA-RANGE-STREAM：固定緩衝邊讀邊送的流程 ─────────────────────────────

namespace {

  struct range_harness_t {
    std::uint64_t total = 0;
    std::uint64_t offset = 0;
    std::uint64_t read_calls = 0;
    std::uint64_t start_calls = 0;
    std::uint64_t send_calls = 0;
    std::uint64_t fail_read_at = 0;
    std::uint64_t fail_after_got_at = 0;
    std::uint64_t short_read_at = 0;
    std::uint64_t over_read_at = 0;
    std::uint64_t fail_send_at = 0;
    std::uint64_t cancel_after_send = 0;
    std::uint64_t max_read_want = 0;
    bool bad_read = false;
    bool bad_send = false;
    std::string received;
    static char value_at(std::uint64_t at) {
      return static_cast<char>((at * 131u + 17u) & 0xffu);
    }
  };

  struct guarded_buffer_t {
    static constexpr std::size_t k_guard = 64;
    std::vector<char> bytes;
    std::size_t size = 0;
    explicit guarded_buffer_t(std::size_t n): bytes(k_guard + n + k_guard, 0), size(n) {
      std::fill(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(k_guard), static_cast<char>(0x5a));
      std::fill(bytes.begin() + static_cast<std::ptrdiff_t>(k_guard + n), bytes.end(), static_cast<char>(0xa5));
    }
    char *data() {
      return bytes.data() + k_guard;
    }
    bool guards_ok() const {
      for (std::size_t i = 0; i < k_guard; i++) {
        if (bytes[i] != 0x5a || bytes[k_guard + size + i] != static_cast<char>(0xa5)) {
          return false;
        }
      }
      return true;
    }
  };

  media_range_send::result_t run_range_fuzz(range_harness_t &h, std::uint64_t length, std::size_t buffer_size, guarded_buffer_t &buffer) {
    auto read = [&](std::uint64_t at, char *dst, std::size_t want, std::size_t *got) {
      h.read_calls++;
      if (want > buffer_size) {
        h.bad_read = true;
      }
      h.max_read_want = std::max<std::uint64_t>(h.max_read_want, want);
      *got = 0;
      if (h.fail_read_at != 0 && h.read_calls == h.fail_read_at) {
        if (h.fail_after_got_at != 0) {
          *got = want > 0 ? 1 : 0;
        }
        return false;
      }
      std::size_t n = want;
      if (h.short_read_at != 0 && h.read_calls == h.short_read_at) {
        n = want > 0 ? want - 1 : 0;
      }
      if (h.over_read_at != 0 && h.read_calls == h.over_read_at) {
        n = want + 7;
      }
      if (at + n > h.total) {
        n = at >= h.total ? 0 : static_cast<std::size_t>(h.total - at);
      }
      for (std::size_t i = 0; i < n && i < want; i++) {
        dst[i] = range_harness_t::value_at(at + i);
      }
      *got = (h.over_read_at != 0 && h.read_calls == h.over_read_at) ? want + 7 : n;
      return true;
    };
    auto start = [&](std::uint64_t total) {
      h.start_calls++;
      return total == length;
    };
    auto send = [&](const char *data, std::size_t n) {
      h.send_calls++;
      if (n > buffer_size) {
        h.bad_send = true;
      }
      if (h.fail_send_at != 0 && h.send_calls == h.fail_send_at) {
        return false;
      }
      h.received.append(data, n);
      return true;
    };
    auto cancelled = [&]() {
      return h.cancel_after_send != 0 && h.send_calls >= h.cancel_after_send;
    };
    return media_range_send::stream(h.offset, length, buffer.data(), buffer_size, read, start, send, cancelled);
  }

}  // namespace

TEST(SrvParserFuzz, MediaRangeSendRandomizedMutatedRanges) {
  rng_t r(0x52414e4745ull);
  const std::size_t sizes[] = {1, 2, 3, 7, 16, 63, 64, 255, 256, 1024, 4096};
  for (int iter = 0; iter < 400; iter++) {
    const std::size_t buf_size = sizes[r.pick(sizeof(sizes) / sizeof(sizes[0]))];
    guarded_buffer_t buffer(buf_size);
    range_harness_t h;
    h.offset = r.next() % 100000;
    h.total = h.offset + 1 + r.next() % 200000;
    const std::uint64_t room = h.total - h.offset;
    const std::uint64_t length = 1 + r.next() % std::max<std::uint64_t>(1, std::min<std::uint64_t>(room, 120000));
    const auto kind = r.pick(10);
    if (kind == 0) {
      h.fail_read_at = 1 + r.pick(8);
      if (r.pick(2) == 0) {
        h.fail_after_got_at = 1;
      }
    }
    else if (kind == 1) {
      h.short_read_at = 1 + r.pick(8);
    }
    else if (kind == 2) {
      h.over_read_at = 1 + r.pick(8);
    }
    else if (kind == 3) {
      h.fail_send_at = 1 + r.pick(8);
    }
    else if (kind == 4) {
      h.cancel_after_send = 1 + r.pick(8);
    }
    const media_range_send::result_t res = run_range_fuzz(h, length, buf_size, buffer);
    ASSERT_TRUE(buffer.guards_ok()) << "iter=" << iter;
    EXPECT_FALSE(h.bad_read) << "iter=" << iter;
    EXPECT_FALSE(h.bad_send) << "iter=" << iter;
    EXPECT_LE(h.max_read_want, buf_size);
    EXPECT_LE(res.bytes_sent, length);
    EXPECT_LE(res.bytes_read, length);
    EXPECT_EQ(h.received.size(), static_cast<std::size_t>(res.bytes_sent));
    if (res.ok()) {
      EXPECT_EQ(res.status, media_range_send::status_e::complete);
      EXPECT_EQ(res.bytes_sent, length);
      EXPECT_EQ(res.bytes_read, length);
      EXPECT_EQ(h.start_calls, 1u);
      for (std::size_t i = 0; i < h.received.size(); i++) {
        ASSERT_EQ(h.received[i], range_harness_t::value_at(h.offset + i)) << "iter=" << iter << " i=" << i;
      }
    }
    if (res.status == media_range_send::status_e::complete) {
      EXPECT_EQ(res.bytes_sent, length);
    }
  }
}

// ── §MEDIA-WORK-SLOTS：名額計數的亂數操作序列 ─────────────────────────────

TEST(SrvParserFuzz, MediaWorkSlotsRandomizedOperations) {
  rng_t r(0x534c4f54ull);
  media_work_slots::slots_t slots(media_work_slots::limits_t {3, 4, 2, 5});
  media_work_slots::lease_t leases[8] = {
    media_work_slots::lease_t(slots, media_work_slots::kind_e::short_job),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::short_job),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::range_stream),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::range_stream),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::range_open),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::thumbnail),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::thumbnail),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::range_open),
  };
  for (int op = 0; op < 2000; op++) {
    const int i = static_cast<int>(r.pick(8));
    if (r.pick(2) == 0) {
      media_work_slots::counts_t counts;
      const bool got = leases[i].try_acquire(&counts);
      const auto snap = slots.snapshot();
      EXPECT_GE(snap.short_jobs, 0);
      EXPECT_GE(snap.range_streams, 0);
      EXPECT_GE(snap.thumbnails, 0);
      EXPECT_GE(snap.ranges_open, 0);
      EXPECT_LE(snap.short_jobs, 3);
      EXPECT_LE(snap.range_streams, 4);
      EXPECT_LE(snap.thumbnails, 2);
      EXPECT_LE(snap.ranges_open, 5);
      (void) got;
    }
    else {
      leases[i].release();
    }
    const auto snap = slots.snapshot();
    EXPECT_GE(snap.short_jobs, 0);
    EXPECT_GE(snap.range_streams, 0);
    EXPECT_GE(snap.thumbnails, 0);
    EXPECT_GE(snap.ranges_open, 0);
    EXPECT_LE(snap.short_jobs, 3);
    EXPECT_LE(snap.range_streams, 4);
    EXPECT_LE(snap.thumbnails, 2);
    EXPECT_LE(snap.ranges_open, 5);
    int held = 0;
    for (const auto &l : leases) {
      held += l.held() ? 1 : 0;
    }
    EXPECT_LE(held, 8);
    EXPECT_GE(held, 0);
  }
  for (auto &l : leases) {
    l.release();
  }
  const auto end = slots.snapshot();
  EXPECT_EQ(end.short_jobs, 0);
  EXPECT_EQ(end.range_streams, 0);
  EXPECT_EQ(end.thumbnails, 0);
  EXPECT_EQ(end.ranges_open, 0);
  // 名額都還回去後，各類都拿得到自己的上限
  media_work_slots::lease_t full[8] = {
    media_work_slots::lease_t(slots, media_work_slots::kind_e::short_job),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::short_job),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::short_job),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::range_stream),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::thumbnail),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::thumbnail),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::range_open),
    media_work_slots::lease_t(slots, media_work_slots::kind_e::range_open),
  };
  for (int i = 0; i < 5; i++) {
    media_work_slots::counts_t counts;
    EXPECT_TRUE(full[i].try_acquire(&counts)) << "i=" << i;
  }
}

// ── self_update_policy：self_update.bad 紀錄解析／格式化 ───────────────────

TEST(SrvParserFuzz, SelfUpdateBadRecordRandomizedText) {
  namespace p = self_update_policy;
  const char *seeds[] = {
    "2.1.204 1800000000",
    "2.1.204 1800000000 start",
    "2.1.204 1800000000 install",
    "",
    "   \t\r\n",
    " 2.1.205\t 1800000001   install  extra",
  };
  rng_t r(0x555044415445ull);
  for (int iter = 0; iter < 1200; iter++) {
    std::string s = seeds[r.pick(sizeof(seeds) / sizeof(seeds[0]))];
    s = mutate(s, r, 1 + static_cast<int>(r.pick(6)));
    const auto rec = p::parse_bad_version_record(s);
    for (const char c : rec.version) {
      EXPECT_NE(c, ' ') << "iter=" << iter;
      EXPECT_NE(c, '\t');
      EXPECT_NE(c, '\r');
      EXPECT_NE(c, '\n');
    }
    EXPECT_TRUE(rec.reason == p::bad_reason_e::start || rec.reason == p::bad_reason_e::install);
    // 格式化合法版號後再解析要得到同一個版號與原因
    static const char versions[] = "2.1.204";
    std::string version;
    const std::size_t vn = 1 + r.pick(12);
    for (std::size_t i = 0; i < vn; i++) {
      version.push_back((r.pick(3) == 0) ? " "[(0)] : versions[r.pick(sizeof(versions) - 1)]);
    }
    const auto reason = r.pick(2) ? p::bad_reason_e::install : p::bad_reason_e::start;
    const std::string line = p::format_bad_version_record(version, reason, static_cast<std::int64_t>(r.next() & 0x7fffffff));
    const auto parsed = p::parse_bad_version_record(line);
    if (!line.empty()) {
      EXPECT_FALSE(parsed.version.empty());
      EXPECT_EQ(parsed.reason, reason);
      EXPECT_EQ(line.find('\n'), std::string::npos);
    }
  }
  // last_nonempty_line：長度上限、沒有換行、全空白回空字串
  for (int iter = 0; iter < 400; iter++) {
    std::string s;
    const int lines = static_cast<int>(r.pick(8));
    for (int i = 0; i < lines; i++) {
      const int len = static_cast<int>(r.pick(80));
      for (int j = 0; j < len; j++) {
        s.push_back("abc 123\r\t "[(r.next()) % 10]);
      }
      if (r.pick(3) != 0) {
        s.push_back('\n');
      }
    }
    const std::size_t max_len = 1 + r.pick(40);
    const std::string out = p::last_nonempty_line(s, max_len);
    EXPECT_LE(out.size(), max_len);
    EXPECT_EQ(out.find('\n'), std::string::npos);
    if (!out.empty() && out.size() < max_len) {
      // 沒被截斷時前後都已去掉空白與 CR
      EXPECT_NE(out.front(), ' ');
      EXPECT_NE(out.front(), '\t');
      EXPECT_NE(out.front(), '\r');
      EXPECT_NE(out.back(), ' ');
      EXPECT_NE(out.back(), '\t');
      EXPECT_NE(out.back(), '\r');
    }
  }
}

// ── vr_steam_update / vr_steam_relaunch：遠端／本機日誌行與診斷格式 ─────────

TEST(SrvParserFuzz, SteamUpdateAndRelaunchLines) {
  rng_t r(0x535445414dull);
  const std::string legal = "[2026-12-24 12:34:56] AppID 488310 state changed : Update Required,Fully Installed,App Running";
  for (int iter = 0; iter < 800; iter++) {
    const std::string line = mutate(legal, r, 1 + static_cast<int>(r.pick(5)));
    auto st = vr::steam_update::parse_state(line, 488310);
    if (st) {
      const bool has_update = line.find("Update ") != std::string::npos;
      EXPECT_GE(static_cast<int>(st->pending), static_cast<int>(has_update));
    }
    vr::steam_update::tracker_t tracker(488310);
    tracker.feed(line);
    (void) tracker.done();
  }
  for (uint32_t appid : {0u, 1u, 488310u, 0xffffffffu}) {
    for (int iter = 0; iter < 100; iter++) {
      std::string line = "] AppID " + std::to_string(appid) + " state changed : ";
      line += mutate("Update Required,Fully Installed,App Running,Update Running", r, 2);
      auto st = vr::steam_update::parse_state(line, appid);
      ASSERT_TRUE(st.has_value());
      EXPECT_EQ(st->app_running, vr::steam_update::detail::has_flag(line.substr(line.find(" : ") + 3), "App Running"));
    }
  }
  // 診斷格式：任意長度與控制字元的輸入不能讓 token 超長或留下換行
  for (int iter = 0; iter < 500; iter++) {
    vr::steam_relaunch::diag_input_t d;
    d.appid = static_cast<uint32_t>(r.next());
    d.elapsed_ms = static_cast<std::int64_t>(r.next() % 1000000);
    d.track_task = mutate("task-name_01 abc\r\n", r, 3);
    d.dialog = mutate("dialog text", r, 3);
    d.busy = mutate("busy-task", r, 3);
    d.track_state = static_cast<int>(r.pick(8));
    d.app_seen = r.pick(2) != 0;
    d.prev_running_at_launch = r.pick(2) != 0;
    d.content_app_running = r.pick(2) != 0;
    const std::string out = vr::steam_relaunch::format_diag(d);
    EXPECT_EQ(out.find('\n'), std::string::npos);
    EXPECT_EQ(out.find('\r'), std::string::npos);
    EXPECT_NE(out.find("[VIPLE-VR-LAUNCH-DIAG] appid=" + std::to_string(d.appid)), std::string::npos);
    const char *reason = vr::steam_relaunch::reason_name(vr::steam_relaunch::classify(d));
    EXPECT_NE(reason, nullptr);
    EXPECT_GT(std::strlen(reason), 0u);
    const std::string tok = vr::steam_relaunch::detail::token(d.track_task);
    EXPECT_LE(tok.size(), 64u);
    EXPECT_FALSE(tok.empty());
  }
}
