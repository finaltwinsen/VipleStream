/**
 * @file tests/unit/test_tunnel_binary_handlers.cpp
 * @brief 兩條中繼隧道並存時，後來的不可蓋掉先來的，先結束的也不可清掉別人的。
 */
#include "../tests_common.h"

#include <atomic>
#include <chrono>
#include <src/tunnel_binary_handlers.h>
#include <thread>

namespace {
  const std::uint8_t kPacket[3] = {1, 2, 3};
}

TEST(TunnelBinaryHandlers, SecondTunnelDoesNotReplaceTheFirst) {
  relay::tunnel_binary_handlers_t t;
  int a = 0, b = 0, got = 0;
  t.add(&a, [&](const std::uint8_t *d, std::size_t n) {
    ++a;
    got = static_cast<int>(n) * 10 + d[2];
  });
  t.add(&b, [&](const std::uint8_t *, std::size_t) {
    ++b;
  });
  t.deliver(kPacket, sizeof(kPacket));
  EXPECT_EQ(a, 1);
  EXPECT_EQ(b, 1);
  EXPECT_EQ(got, 33);
}

TEST(TunnelBinaryHandlers, StoppingOneKeepsTheOther) {
  relay::tunnel_binary_handlers_t t;
  int a = 0, b = 0;
  t.add(&a, [&](const std::uint8_t *, std::size_t) {
    ++a;
  });
  t.add(&b, [&](const std::uint8_t *, std::size_t) {
    ++b;
  });
  t.remove(&b);
  t.remove(&b);  // 可以重複
  t.deliver(kPacket, sizeof(kPacket));
  EXPECT_EQ(a, 1);
  EXPECT_EQ(b, 0);
}

TEST(TunnelBinaryHandlers, ReRegisteringReplacesOwnSlotOnly) {
  relay::tunnel_binary_handlers_t t;
  int owner = 0, first = 0, second = 0;
  t.add(&owner, [&](const std::uint8_t *, std::size_t) {
    ++first;
  });
  t.add(&owner, [&](const std::uint8_t *, std::size_t) {
    ++second;
  });
  t.deliver(kPacket, sizeof(kPacket));
  EXPECT_EQ(first, 0);
  EXPECT_EQ(second, 1);
  t.add(&owner, {});  // 空的＝移除，不可呼叫空的 std::function
  t.deliver(kPacket, sizeof(kPacket));
  EXPECT_EQ(second, 1);
}

TEST(TunnelBinaryHandlers, RemoveWaitsForTheRunningCall) {
  relay::tunnel_binary_handlers_t t;
  int owner = 0;
  std::atomic<bool> entered {false}, finished {false};
  t.add(&owner, [&](const std::uint8_t *, std::size_t) {
    entered = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    finished = true;
  });
  std::thread rx([&]() {
    t.deliver(kPacket, sizeof(kPacket));
  });
  while (!entered) {
    std::this_thread::yield();
  }
  t.remove(&owner);
  EXPECT_TRUE(finished);
  rx.join();
}
