#include "server/decay_scheduler.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

namespace nvecd::server {
namespace {

constexpr int kIntervalSec = 3600;
constexpr double kAlpha = 0.5;
constexpr uint64_t kLastDecaySec = 1'700'000'000;

struct Call {
  double alpha;
  uint64_t decay_time_sec;
};

/// Records every maintenance call and applies it to @p index, as the server does after logging it.
DecayScheduler::MaintenanceCallback Recording(events::CoOccurrenceIndex& index, std::vector<Call>& calls) {
  return [&index, &calls](double alpha, uint64_t decay_time_sec) -> utils::Expected<void, utils::Error> {
    calls.push_back({alpha, decay_time_sec});
    index.ApplyDecay(alpha, decay_time_sec);
    return {};
  };
}

std::function<uint64_t()> FixedClock(uint64_t now_sec) {
  return [now_sec]() { return now_sec; };
}

TEST(DecaySchedulerTest, CatchesUpMissedTicksOnStart) {
  events::CoOccurrenceIndex index;
  index.ApplyDecay(1.0, kLastDecaySec);
  std::vector<Call> calls;

  const uint64_t now = kLastDecaySec + 3 * kIntervalSec + kIntervalSec / 2;
  DecayScheduler scheduler(&index, kIntervalSec, kAlpha, Recording(index, calls), FixedClock(now));
  scheduler.Start();
  scheduler.Stop();

  ASSERT_EQ(calls.size(), 1U);
  EXPECT_DOUBLE_EQ(calls[0].alpha, std::pow(kAlpha, 3));
  EXPECT_EQ(calls[0].decay_time_sec, kLastDecaySec + 3 * kIntervalSec);
  EXPECT_EQ(index.GetLastDecayTime(), kLastDecaySec + 3 * kIntervalSec);
  EXPECT_DOUBLE_EQ(index.GetDecayLog(), -std::log(std::pow(kAlpha, 3)));
  EXPECT_EQ(scheduler.FirstDelaySecForTest(), static_cast<uint64_t>(kIntervalSec / 2));
}

TEST(DecaySchedulerTest, NoCallbackBeforeAFullIntervalHasPassed) {
  events::CoOccurrenceIndex index;
  index.ApplyDecay(1.0, kLastDecaySec);
  std::vector<Call> calls;

  DecayScheduler scheduler(&index, kIntervalSec, kAlpha, Recording(index, calls),
                           FixedClock(kLastDecaySec + kIntervalSec - 10));
  scheduler.Start();
  scheduler.Stop();

  EXPECT_TRUE(calls.empty());
  EXPECT_EQ(scheduler.FirstDelaySecForTest(), 10U);
}

TEST(DecaySchedulerTest, StampsTheFirstDecayTimeThroughTheCallback) {
  events::CoOccurrenceIndex index;
  ASSERT_EQ(index.GetLastDecayTime(), 0U);
  std::vector<Call> calls;

  DecayScheduler scheduler(&index, kIntervalSec, kAlpha, Recording(index, calls), FixedClock(kLastDecaySec));
  scheduler.Start();
  scheduler.Stop();

  ASSERT_EQ(calls.size(), 1U);
  EXPECT_DOUBLE_EQ(calls[0].alpha, 1.0);
  EXPECT_EQ(calls[0].decay_time_sec, kLastDecaySec);
  EXPECT_EQ(index.GetLastDecayTime(), kLastDecaySec);
  EXPECT_DOUBLE_EQ(index.GetDecayLog(), 0.0);
  EXPECT_EQ(scheduler.FirstDelaySecForTest(), static_cast<uint64_t>(kIntervalSec));
}

TEST(DecaySchedulerTest, RefusesToDecayWhenTheClockIsUntrusted) {
  const uint64_t untrusted[] = {kLastDecaySec - 1, kLastDecaySec + kMaxDecayCatchUpSec + 1};
  for (const uint64_t now : untrusted) {
    SCOPED_TRACE(now);
    events::CoOccurrenceIndex index;
    index.ApplyDecay(1.0, kLastDecaySec);
    std::vector<Call> calls;

    DecayScheduler scheduler(&index, kIntervalSec, kAlpha, Recording(index, calls), FixedClock(now));
    scheduler.Start();
    scheduler.Stop();

    EXPECT_TRUE(calls.empty());
    EXPECT_EQ(index.GetLastDecayTime(), kLastDecaySec);
    EXPECT_DOUBLE_EQ(index.GetDecayLog(), 0.0);
    EXPECT_EQ(scheduler.FirstDelaySecForTest(), static_cast<uint64_t>(kIntervalSec));
  }
}

TEST(DecaySchedulerTest, FailedCallbackLeavesTheScheduleForTheNextTick) {
  events::CoOccurrenceIndex index;
  index.ApplyDecay(1.0, kLastDecaySec);
  int calls = 0;

  DecayScheduler scheduler(
      &index, kIntervalSec, kAlpha,
      [&](double, uint64_t) -> utils::Expected<void, utils::Error> {
        ++calls;
        return utils::MakeUnexpected(utils::MakeError(utils::ErrorCode::kEventDecayFailed, "injected failure"));
      },
      FixedClock(kLastDecaySec + kIntervalSec));
  scheduler.Start();
  scheduler.Stop();

  EXPECT_EQ(calls, 1);
  EXPECT_EQ(index.GetLastDecayTime(), kLastDecaySec);
  EXPECT_DOUBLE_EQ(index.GetDecayLog(), 0.0);
  // The refused interval is overdue, so the retry comes after the shortest delay.
  EXPECT_EQ(scheduler.FirstDelaySecForTest(), 1U);
}

TEST(DecaySchedulerTest, SweepPausesWhileAForkSnapshotRuns) {
  events::CoOccurrenceIndex index;
  std::atomic<bool> fork_running{true};
  std::atomic<int> consulted{0};
  std::vector<Call> calls;

  // Decay disabled: the sweep still runs.
  DecayScheduler scheduler(&index, 0, kAlpha, Recording(index, calls), FixedClock(kLastDecaySec), [&]() {
    consulted.fetch_add(1);
    return fork_running.load();
  });
  scheduler.Start();
  ASSERT_TRUE(scheduler.IsRunning());

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (consulted.load() < 2 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_GE(consulted.load(), 2);
  EXPECT_EQ(index.GetStatistics().sweep_passes, 0U);

  fork_running.store(false);
  while (index.GetStatistics().sweep_passes == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  scheduler.Stop();

  EXPECT_GT(index.GetStatistics().sweep_passes, 0U);
  EXPECT_TRUE(calls.empty());
}

TEST(DecaySchedulerTest, DisabledDecaySkipsTheCatchUpTick) {
  events::CoOccurrenceIndex index;
  index.ApplyDecay(1.0, kLastDecaySec);
  std::vector<Call> calls;

  DecayScheduler scheduler(&index, kIntervalSec, kAlpha, Recording(index, calls),
                           FixedClock(kLastDecaySec + 3 * kIntervalSec));
  scheduler.SetDecayEnabled(false);
  scheduler.Start();
  scheduler.Stop();

  EXPECT_TRUE(calls.empty());
  EXPECT_EQ(index.GetLastDecayTime(), kLastDecaySec);
}

TEST(DecaySchedulerTest, ReenablingDecayRunsNothingAtOnce) {
  events::CoOccurrenceIndex index;
  index.ApplyDecay(1.0, kLastDecaySec);
  std::vector<Call> calls;

  DecayScheduler scheduler(&index, kIntervalSec, kAlpha, Recording(index, calls),
                           FixedClock(kLastDecaySec + 3 * kIntervalSec));
  scheduler.SetDecayEnabled(false);
  scheduler.Start();
  scheduler.SetDecayEnabled(true);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  scheduler.Stop();

  EXPECT_TRUE(calls.empty());
}

}  // namespace
}  // namespace nvecd::server
