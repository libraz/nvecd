#include "utils/periodic_worker.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace nvecd::utils {
namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;

TEST(PeriodicWorkerTest, StopReturnsWithoutWaitingOutThePeriod) {
  std::atomic<int> ticks{0};
  PeriodicWorker worker;
  worker.Start(std::chrono::seconds(10), [&]() { ticks.fetch_add(1); });

  const auto begin = steady_clock::now();
  worker.Stop();

  EXPECT_LT(steady_clock::now() - begin, milliseconds(200));
  EXPECT_EQ(ticks.load(), 0);
}

TEST(PeriodicWorkerTest, TicksRepeatedlyUntilStopped) {
  std::atomic<int> ticks{0};
  PeriodicWorker worker;
  worker.Start(milliseconds(10), [&]() { ticks.fetch_add(1); });
  std::this_thread::sleep_for(milliseconds(150));
  worker.Stop();

  const int after_stop = ticks.load();
  EXPECT_GE(after_stop, 2);
  std::this_thread::sleep_for(milliseconds(50));
  EXPECT_EQ(ticks.load(), after_stop);
}

TEST(PeriodicWorkerTest, FirstTickHonoursFirstDelay) {
  std::atomic<int> ticks{0};
  std::atomic<int64_t> first_tick_ns{0};
  PeriodicWorker worker;
  const auto begin = steady_clock::now();
  worker.Start(
      std::chrono::seconds(10),
      [&]() {
        if (ticks.fetch_add(1) == 0) {
          first_tick_ns.store(
              std::chrono::duration_cast<std::chrono::nanoseconds>(steady_clock::now() - begin).count());
        }
      },
      milliseconds(20));

  const auto deadline = begin + std::chrono::seconds(5);
  while (ticks.load() == 0 && steady_clock::now() < deadline) {
    std::this_thread::sleep_for(milliseconds(5));
  }
  // The second tick is a full period away, so Stop() finds exactly one.
  worker.Stop();

  ASSERT_EQ(ticks.load(), 1);
  EXPECT_GE(first_tick_ns.load(), std::chrono::nanoseconds(milliseconds(20)).count());
  EXPECT_LT(first_tick_ns.load(), std::chrono::nanoseconds(std::chrono::seconds(5)).count());
}

TEST(PeriodicWorkerTest, StopIsIdempotentAndWorkerCanRestart) {
  std::atomic<int> ticks{0};
  PeriodicWorker worker;
  worker.Stop();
  worker.Start(milliseconds(5), [&]() { ticks.fetch_add(1); });
  worker.Stop();
  worker.Stop();

  const int first_run = ticks.load();
  worker.Start(milliseconds(5), [&]() { ticks.fetch_add(1); });
  std::this_thread::sleep_for(milliseconds(100));
  worker.Stop();
  EXPECT_GT(ticks.load(), first_run);
}

}  // namespace
}  // namespace nvecd::utils
