/**
 * @file connection_budget_test.cpp
 * @brief Slot and per-address accounting of the connection budget shared by every listener
 */

#include "server/connection_budget.h"

#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "server/server_types.h"

namespace {

using nvecd::server::ConnectionBudget;

TEST(ConnectionBudgetTest, SlotsStopAtTheLimitAndComeBackOnRelease) {
  ConnectionBudget budget(2);
  EXPECT_TRUE(budget.TryAcquire());
  EXPECT_TRUE(budget.TryAcquire());
  EXPECT_FALSE(budget.TryAcquire());
  EXPECT_EQ(budget.Used(), 2U);
  budget.Release();
  EXPECT_TRUE(budget.TryAcquire());
}

TEST(ConnectionBudgetTest, ZeroSlotsRefuseEveryConnection) {
  ConnectionBudget budget(0);
  EXPECT_FALSE(budget.TryAcquire());
  EXPECT_EQ(budget.Used(), 0U);
}

TEST(ConnectionBudgetTest, AddressCountStopsAtTheLimitAndComesBackOnRelease) {
  ConnectionBudget budget(10, 2);  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  EXPECT_TRUE(budget.TryAcquireAddress("10.0.0.1"));
  EXPECT_TRUE(budget.TryAcquireAddress("10.0.0.1"));
  EXPECT_FALSE(budget.TryAcquireAddress("10.0.0.1"));
  EXPECT_EQ(budget.AddressCount("10.0.0.1"), 2U);

  // Another address has its own count.
  EXPECT_TRUE(budget.TryAcquireAddress("10.0.0.2"));
  EXPECT_EQ(budget.AddressCount("10.0.0.2"), 1U);

  budget.ReleaseAddress("10.0.0.1");
  EXPECT_EQ(budget.AddressCount("10.0.0.1"), 1U);
  EXPECT_TRUE(budget.TryAcquireAddress("10.0.0.1"));
}

TEST(ConnectionBudgetTest, ZeroPerAddressLimitCountsWithoutRefusing) {
  ConnectionBudget budget(10, 0);                            // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  for (int connection = 0; connection < 50; ++connection) {  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    ASSERT_TRUE(budget.TryAcquireAddress("10.0.0.1"));
  }
  EXPECT_EQ(budget.AddressCount("10.0.0.1"), 50U);
  for (int connection = 0; connection < 50; ++connection) {  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    budget.ReleaseAddress("10.0.0.1");
  }
  EXPECT_EQ(budget.AddressCount("10.0.0.1"), 0U);

  // A release with nothing counted does not wrap below zero.
  budget.ReleaseAddress("10.0.0.1");
  EXPECT_EQ(budget.AddressCount("10.0.0.1"), 0U);
  EXPECT_TRUE(budget.TryAcquireAddress("10.0.0.1"));
  EXPECT_EQ(budget.AddressCount("10.0.0.1"), 1U);
}

TEST(ConnectionBudgetTest, PeerWithoutAnIpAddressIsNeverCounted) {
  ConnectionBudget budget(10, 1);  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
  const std::string unix_peer(nvecd::server::kUnixPeer);
  for (int connection = 0; connection < 3; ++connection) {
    EXPECT_TRUE(budget.TryAcquireAddress(unix_peer));
    EXPECT_TRUE(budget.TryAcquireAddress(""));
  }
  EXPECT_EQ(budget.AddressCount(unix_peer), 0U);
  EXPECT_EQ(budget.AddressCount(""), 0U);
  budget.ReleaseAddress(unix_peer);
  EXPECT_EQ(budget.AddressCount(unix_peer), 0U);
}

TEST(ConnectionBudgetTest, ConcurrentAcquisitionNeverExceedsTheLimits) {
  constexpr size_t kSlots = 8;
  constexpr size_t kPerAddress = 3;
  constexpr int kThreads = 16;
  constexpr int kAttempts = 2000;
  ConnectionBudget budget(kSlots, kPerAddress);
  std::atomic<size_t> slot_peak{0};
  std::atomic<size_t> address_peak{0};

  auto record_peak = [](std::atomic<size_t>& peak, size_t seen) {
    size_t current = peak.load();
    while (seen > current && !peak.compare_exchange_weak(current, seen)) {
    }
  };

  std::vector<std::thread> threads;
  for (int index = 0; index < kThreads; ++index) {
    threads.emplace_back([&] {
      for (int attempt = 0; attempt < kAttempts; ++attempt) {
        if (!budget.TryAcquire()) {
          continue;
        }
        record_peak(slot_peak, budget.Used());
        if (budget.TryAcquireAddress("10.0.0.1")) {
          record_peak(address_peak, budget.AddressCount("10.0.0.1"));
          budget.ReleaseAddress("10.0.0.1");
        }
        budget.Release();
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  EXPECT_LE(slot_peak.load(), kSlots);
  EXPECT_LE(address_peak.load(), kPerAddress);
  EXPECT_EQ(budget.Used(), 0U);
  EXPECT_EQ(budget.AddressCount("10.0.0.1"), 0U);
}

}  // namespace
