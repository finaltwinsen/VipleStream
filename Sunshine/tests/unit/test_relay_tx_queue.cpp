/**
 * @file tests/unit/test_relay_tx_queue.cpp
 * @brief §WS-LOSS-1214：host 經 relay WebSocket 送隧道封包的送出佇列（relay_tx_queue.h）與訊框組裝（relay_ws_frame.h）。
 */
#include "../tests_common.h"

#include <src/relay_tx_queue.h>
#include <src/relay_ws_frame.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {
  using relay_txq::clock;
  using std::chrono::milliseconds;

  std::vector<std::uint8_t> bytes(std::size_t n, std::uint8_t v) {
    return std::vector<std::uint8_t>(n, v);
  }

  TEST(RelayTxQueue, PushTakeKeepsOrderAndRecycles) {
    relay_txq::queue_t q;
    const auto t0 = clock::now();
    for (std::uint8_t i = 0; i < 5; ++i) {
      const auto b = bytes(100, i);
      ASSERT_TRUE(q.push(b.data(), b.size(), t0));
    }
    EXPECT_EQ(q.size(), 5u);
    EXPECT_EQ(q.bytes(), 500u);
    std::vector<relay_txq::item_t> out;
    clock::duration wait {};
    EXPECT_EQ(q.take(t0 + milliseconds(3), out, &wait), 5u);
    EXPECT_EQ(wait, milliseconds(3));
    ASSERT_EQ(out.size(), 5u);
    for (std::uint8_t i = 0; i < 5; ++i) {
      EXPECT_EQ(out[i].data, bytes(100, i));
    }
    EXPECT_TRUE(q.empty());
    EXPECT_EQ(q.bytes(), 0u);
    q.recycle(out);
    EXPECT_TRUE(out.empty());
    // 還回來的緩衝區再拿來用，內容要是新的
    const auto b = bytes(7, 0xAB);
    ASSERT_TRUE(q.push(b.data(), b.size(), t0));
    q.take(t0, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].data, b);
    EXPECT_EQ(q.counters().queued, 6u);
  }

  TEST(RelayTxQueue, OverflowDropsNewOnly) {
    relay_txq::limits_t lim;
    lim.max_bytes = 1000;
    relay_txq::queue_t q(lim);
    const auto t0 = clock::now();
    const auto b = bytes(400, 1);
    EXPECT_TRUE(q.push(b.data(), b.size(), t0));
    EXPECT_TRUE(q.push(b.data(), b.size(), t0));
    EXPECT_FALSE(q.push(b.data(), b.size(), t0));  // 1200 > 1000
    EXPECT_EQ(q.counters().overflow, 1u);
    EXPECT_EQ(q.bytes(), 800u);
    const auto small = bytes(200, 2);
    EXPECT_TRUE(q.push(small.data(), small.size(), t0));  // 剛好 1000
  }

  TEST(RelayTxQueue, ExpiresStaleOnTake) {
    relay_txq::limits_t lim;
    lim.max_age = milliseconds(250);
    relay_txq::queue_t q(lim);
    const auto t0 = clock::now();
    const auto b = bytes(10, 1);
    q.push(b.data(), b.size(), t0);
    q.push(b.data(), b.size(), t0 + milliseconds(100));
    q.push(b.data(), b.size(), t0 + milliseconds(300));
    std::vector<relay_txq::item_t> out;
    // 現在 t0+400：前兩個排了 400／300 ms（超過 250）丟掉，第三個 100 ms 留著
    EXPECT_EQ(q.take(t0 + milliseconds(400), out), 1u);
    EXPECT_EQ(q.counters().expired, 2u);
    EXPECT_EQ(q.bytes(), 0u);
    // 剛好等於 max_age 不算太舊
    q.push(b.data(), b.size(), t0);
    out.clear();
    EXPECT_EQ(q.take(t0 + milliseconds(250), out), 1u);
  }

  TEST(RelayTxQueue, BatchLimitTakesAtLeastOne) {
    relay_txq::limits_t lim;
    lim.max_batch_bytes = 3000;
    lim.max_bytes = 1 << 20;
    relay_txq::queue_t q(lim);
    const auto t0 = clock::now();
    const auto b = bytes(1400, 1);
    for (int i = 0; i < 5; ++i) {
      q.push(b.data(), b.size(), t0);
    }
    std::vector<relay_txq::item_t> out;
    EXPECT_EQ(q.take(t0, out), 2u);  // 2800 ≤ 3000，第三個會超過
    EXPECT_EQ(q.size(), 3u);
    // 單一個就超過批次上限：仍然要取（否則永遠送不出去）
    const auto big = bytes(5000, 2);
    relay_txq::queue_t q2(lim);
    q2.push(big.data(), big.size(), t0);
    out.clear();
    EXPECT_EQ(q2.take(t0, out), 1u);
  }

  TEST(RelayTxQueue, ClearCountsDropped) {
    relay_txq::queue_t q;
    const auto t0 = clock::now();
    const auto b = bytes(10, 1);
    q.push(b.data(), b.size(), t0);
    q.push(b.data(), b.size(), t0);
    EXPECT_EQ(q.clear(), 2u);
    EXPECT_EQ(q.counters().cleared, 2u);
    EXPECT_TRUE(q.empty());
    EXPECT_EQ(q.bytes(), 0u);
  }

  // §RELAY-WS-RATE：碼率控制看的積壓。送出執行緒卡在 send 裡時，取出去的那一批也要算（佇列本身可能是空的）
  TEST(RelayTxQueue, BacklogIncludesTheBatchBeingSent) {
    relay_txq::limits_t lim;
    lim.max_batch_bytes = 3000;
    relay_txq::queue_t q(lim);
    const auto t0 = clock::now();
    EXPECT_EQ(q.backlog(t0).bytes, 0u);
    EXPECT_EQ(q.backlog(t0).oldest, clock::duration::zero());
    const auto b = bytes(1400, 1);
    for (int i = 0; i < 4; ++i) {
      q.push(b.data(), b.size(), t0 + milliseconds(i * 10));
    }
    EXPECT_EQ(q.backlog(t0 + milliseconds(50)).bytes, 5600u);
    EXPECT_EQ(q.backlog(t0 + milliseconds(50)).oldest, milliseconds(50));

    std::vector<relay_txq::item_t> out;
    EXPECT_EQ(q.take(t0 + milliseconds(50), out), 2u);
    // 卡在 send 裡：等待時間繼續長
    EXPECT_EQ(q.backlog(t0 + milliseconds(120)).bytes, 5600u);
    EXPECT_EQ(q.backlog(t0 + milliseconds(120)).oldest, milliseconds(120));
    q.recycle(out);
    // 送完了：剩佇列裡的兩個，最舊的是 t0+20
    EXPECT_EQ(q.backlog(t0 + milliseconds(120)).bytes, 2800u);
    EXPECT_EQ(q.backlog(t0 + milliseconds(120)).oldest, milliseconds(100));
    EXPECT_EQ(q.backlog(t0).oldest, clock::duration::zero());  // 入列時刻比取樣還新（不同執行緒取的時刻）
  }

  TEST(RelayTxQueue, BacklogCountsCongestionDropsOnly) {
    relay_txq::limits_t lim;
    lim.max_bytes = 1000;
    lim.max_age = milliseconds(250);
    relay_txq::queue_t q(lim);
    const auto t0 = clock::now();
    const auto b = bytes(600, 1);
    q.push(b.data(), b.size(), t0);
    q.push(b.data(), b.size(), t0);  // 滿了
    EXPECT_EQ(q.backlog(t0).dropped, 1u);
    std::vector<relay_txq::item_t> out;
    EXPECT_EQ(q.take(t0 + milliseconds(300), out), 0u);  // 排太久
    EXPECT_EQ(q.backlog(t0).dropped, 2u);
    EXPECT_EQ(q.backlog(t0 + milliseconds(400)).oldest, clock::duration::zero());  // 沒有東西在送
    q.push(b.data(), b.size(), t0);
    q.clear();  // 斷線清掉的不算塞車
    EXPECT_EQ(q.backlog(t0).dropped, 2u);
  }

  // 原本的問題：三條執行緒（影像、音訊、控制）同時送，搶不到送出鎖就丟。佇列版本在沒有真的塞住時一個都不能丟，
  // 而且同一條執行緒送的順序要保持。
  TEST(RelayTxQueue, ConcurrentProducersLoseNothing) {
    relay_txq::limits_t lim;
    // §REVIEW-1215 SV-R087：上限要大於總產生量（3×20000×1200＝72 MB）。原本的 64 MiB 在消費執行緒被餓到時會溢出而誤報失敗
    lim.max_bytes = 128u << 20;  // 測試不模擬塞住
    lim.max_age = std::chrono::seconds(60);
    relay_txq::queue_t q(lim);
    std::mutex m;
    std::condition_variable cv;
    bool stop = false;
    constexpr int k_threads = 3;
    constexpr int k_per_thread = 20000;
    std::vector<std::uint32_t> next_seq(k_threads, 0);
    std::atomic<int> out_of_order {0};
    std::uint64_t received = 0;

    std::thread consumer([&] {
      std::vector<relay_txq::item_t> batch;
      for (;;) {
        {
          std::unique_lock<std::mutex> l(m);
          cv.wait(l, [&] {
            return stop || !q.empty();
          });
          if (q.empty() && stop) {
            break;
          }
          q.take(clock::now(), batch);
        }
        for (const auto &it : batch) {
          std::uint32_t tid, seq;
          std::memcpy(&tid, it.data.data(), 4);
          std::memcpy(&seq, it.data.data() + 4, 4);
          if (seq != next_seq[tid]) {
            out_of_order.fetch_add(1);
          }
          next_seq[tid] = seq + 1;
          ++received;
        }
        std::lock_guard<std::mutex> l(m);
        q.recycle(batch);
      }
    });

    std::vector<std::thread> producers;
    for (std::uint32_t tid = 0; tid < k_threads; ++tid) {
      producers.emplace_back([&, tid] {
        std::uint8_t pkt[1200] = {};
        for (std::uint32_t seq = 0; seq < k_per_thread; ++seq) {
          std::memcpy(pkt, &tid, 4);
          std::memcpy(pkt + 4, &seq, 4);
          bool notify;
          {
            std::lock_guard<std::mutex> l(m);
            notify = q.empty();
            ASSERT_TRUE(q.push(pkt, sizeof(pkt), clock::now()));
          }
          if (notify) {
            cv.notify_one();
          }
        }
      });
    }
    for (auto &p : producers) {
      p.join();
    }
    {
      std::lock_guard<std::mutex> l(m);
      stop = true;
    }
    cv.notify_one();
    consumer.join();
    EXPECT_EQ(received, static_cast<std::uint64_t>(k_threads) * k_per_thread);
    EXPECT_EQ(out_of_order.load(), 0);
    EXPECT_EQ(q.counters().overflow, 0u);
    EXPECT_EQ(q.counters().expired, 0u);
  }

  // 一批訊框接在同一個緩衝區：讀的那端要能一個一個完整讀回來（含 126／127 長度格式）
  TEST(RelayWsFrame, AppendedBatchRoundTrips) {
    std::vector<std::uint8_t> wire;
    const std::uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    const std::vector<std::size_t> sizes = {0, 1, 125, 126, 1400, 65535, 65536, 70000};
    std::vector<std::vector<std::uint8_t>> payloads;
    for (std::size_t i = 0; i < sizes.size(); ++i) {
      std::vector<std::uint8_t> p(sizes[i]);
      for (std::size_t j = 0; j < p.size(); ++j) {
        p[j] = static_cast<std::uint8_t>(j * 7 + i);
      }
      relay_ws::append_frame(wire, 0x2, p.data(), p.size(), mask);
      payloads.push_back(std::move(p));
    }
    std::size_t pos = 0;
    auto recv = [&](void *buf, int len) -> int {
      const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(len), wire.size() - pos);
      if (n == 0) {
        return 0;
      }
      std::memcpy(buf, wire.data() + pos, n);
      pos += n;
      return static_cast<int>(n);
    };
    auto timed_out = [](int) {
      return false;
    };
    auto now = [] {
      return std::chrono::steady_clock::now();
    };
    for (std::size_t i = 0; i < payloads.size(); ++i) {
      const auto f = relay_ws::read_frame(recv, timed_out, now, 1u << 20, std::chrono::seconds(1));
      ASSERT_EQ(f.opcode, 0x2) << "frame " << i;
      EXPECT_EQ(f.payload, payloads[i]) << "frame " << i;
    }
    EXPECT_EQ(pos, wire.size());
  }

  TEST(RelayWsFrame, HeaderIsMaskedBinaryWithFin) {
    std::vector<std::uint8_t> wire;
    const std::uint8_t mask[4] = {1, 2, 3, 4};
    const std::uint8_t data[3] = {0x10, 0x20, 0x30};
    relay_ws::append_frame(wire, 0x2, data, 3, mask);
    ASSERT_EQ(wire.size(), 2u + 4u + 3u);
    EXPECT_EQ(wire[0], 0x82);
    EXPECT_EQ(wire[1], 0x80 | 3);
    EXPECT_EQ(wire[6], 0x10 ^ 1);
    EXPECT_EQ(wire[7], 0x20 ^ 2);
    EXPECT_EQ(wire[8], 0x30 ^ 3);
  }

  // §REVIEW-1214 TX-STATS：兩個快照的差；取基準不印不動（新連線的第一個區間只算新連線的）
  TEST(RelayTxStats, DiffAndDropped) {
    relay_txq::totals_t a;
    a.sent = 1000;
    a.send_fail = 1;
    a.no_link = 2;
    a.batches = 300;
    a.queued = 1010;
    a.overflow = 3;
    a.expired = 4;
    a.cleared = 5;
    EXPECT_EQ(a.dropped(), 15u);
    relay_txq::totals_t b = a;
    b.sent += 500;
    b.batches += 100;
    b.cleared += 7;  // 上一條連線斷線時清掉的
    b.no_link += 9;  // 斷線期間
    const auto d = relay_txq::diff(a, b);
    EXPECT_EQ(d.sent, 500u);
    EXPECT_EQ(d.batches, 100u);
    EXPECT_EQ(d.cleared, 7u);
    EXPECT_EQ(d.no_link, 9u);
    EXPECT_EQ(d.dropped(), 16u);
    // 以「斷線後」的快照當新連線的基準：新連線第一個區間不含上一條清掉的
    relay_txq::totals_t c = b;
    c.sent += 200;
    const auto d2 = relay_txq::diff(b, c);
    EXPECT_EQ(d2.sent, 200u);
    EXPECT_EQ(d2.dropped(), 0u);
    EXPECT_EQ(relay_txq::diff(c, c), relay_txq::totals_t {});
  }
}  // namespace
