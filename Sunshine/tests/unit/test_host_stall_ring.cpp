/**
 * @file tests/unit/test_host_stall_ring.cpp
 * @brief §HOST-STALL：廣播端讀編碼端環狀紀錄時，同一槽被覆寫到一半不可拿到新舊混合的欄位。
 */
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "src/host_stall.h"

namespace {
  namespace hs = host_stall;

  void expected_values(std::int64_t frame, hs::recorder_t::encode_values_t &v) {
    v.present_ns = frame * 10 + 1;
    v.ready_ns = frame * 10 + 2;
    v.convert_end_ns = frame * 10 + 3;
    v.encode_start_ns = frame * 10 + 4;
    v.encode_end_ns = frame * 10 + 5;
    v.period_ns = frame * 10 + 6;
    v.applied_kbps = static_cast<std::int32_t>(frame % 100003);
    v.flags = static_cast<std::uint32_t>(frame & 7);
  }

  bool matches(const hs::recorder_t::encode_values_t &v, std::int64_t frame) {
    hs::recorder_t::encode_values_t e;
    expected_values(frame, e);
    return v.present_ns == e.present_ns && v.ready_ns == e.ready_ns && v.convert_end_ns == e.convert_end_ns &&
           v.encode_start_ns == e.encode_start_ns && v.encode_end_ns == e.encode_end_ns && v.period_ns == e.period_ns &&
           v.applied_kbps == e.applied_kbps && v.flags == e.flags;
  }
}  // namespace

TEST(HostStallRing, ConcurrentOverwriteNeverMixesFields) {
  hs::recorder_t rec;
  constexpr std::int64_t kRounds = 400'000;
  for (std::int64_t i = 0; i < static_cast<std::int64_t>(hs::k_ring_slots); ++i) {
    hs::recorder_t::encode_values_t v;
    expected_values(i, v);
    rec.publish(i, v.present_ns, v.ready_ns, v.convert_end_ns, v.encode_start_ns, v.encode_end_ns, v.period_ns, v.applied_kbps, v.flags);
  }

  std::atomic<std::int64_t> about_to_publish {static_cast<std::int64_t>(hs::k_ring_slots)};
  std::atomic<bool> done {false};
  std::atomic<std::uint64_t> bad_reads {0};
  std::atomic<std::uint64_t> good_reads {0};
  std::atomic<std::int64_t> bad_frame {-1};
  std::atomic<std::int64_t> bad_kind {0};  // 1=present, 2=ready, 3=convert, 4=enc_start, 5=enc_end, 6=period, 7=kbps, 8=flags

  auto record_bad = [&](std::int64_t frame, const hs::recorder_t::encode_values_t &v) {
    hs::recorder_t::encode_values_t e;
    expected_values(frame, e);
    std::int64_t kind = 0;
    if (v.present_ns != e.present_ns) kind = 1;
    else if (v.ready_ns != e.ready_ns) kind = 2;
    else if (v.convert_end_ns != e.convert_end_ns) kind = 3;
    else if (v.encode_start_ns != e.encode_start_ns) kind = 4;
    else if (v.encode_end_ns != e.encode_end_ns) kind = 5;
    else if (v.period_ns != e.period_ns) kind = 6;
    else if (v.applied_kbps != e.applied_kbps) kind = 7;
    else if (v.flags != e.flags) kind = 8;
    bad_frame.store(frame, std::memory_order_relaxed);
    bad_kind.store(kind, std::memory_order_relaxed);
    bad_reads.fetch_add(1, std::memory_order_relaxed);
  };

  std::thread writer([&] {
    for (std::int64_t i = static_cast<std::int64_t>(hs::k_ring_slots); i < static_cast<std::int64_t>(hs::k_ring_slots) + kRounds; ++i) {
      about_to_publish.store(i, std::memory_order_release);
      hs::recorder_t::encode_values_t v;
      expected_values(i, v);
      rec.publish(i, v.present_ns, v.ready_ns, v.convert_end_ns, v.encode_start_ns, v.encode_end_ns, v.period_ns, v.applied_kbps, v.flags);
    }
    done.store(true, std::memory_order_release);
  });

  auto reader = [&] {
    hs::recorder_t::encode_values_t v;
    while (!done.load(std::memory_order_acquire)) {
      const std::int64_t next = about_to_publish.load(std::memory_order_acquire);
      const std::int64_t old = next - static_cast<std::int64_t>(hs::k_ring_slots);
      if (old >= 0 && rec.load_encode(old, v)) {
        if (matches(v, old)) {
          good_reads.fetch_add(1, std::memory_order_relaxed);
        } else {
          record_bad(old, v);
        }
      }
      if (rec.load_encode(next, v)) {
        if (matches(v, next)) {
          good_reads.fetch_add(1, std::memory_order_relaxed);
        } else {
          record_bad(next, v);
        }
      }
    }
  };

  std::vector<std::thread> readers;
  for (int i = 0; i < 3; ++i) {
    readers.emplace_back(reader);
  }
  writer.join();
  for (auto &t : readers) {
    t.join();
  }

  EXPECT_GT(good_reads.load(), 0u);
  EXPECT_EQ(bad_reads.load(), 0u) << "frame=" << bad_frame.load() << " field=" << bad_kind.load();
}
