/**
 * @file memory_guard_test.cpp
 * @brief Unit tests for MemoryGuard (scripted sampler, counting trimmer, ticks driven by hand)
 */

#include "server/memory_guard.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace nvecd::server {
namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr uint64_t kLimit = 100 * kMiB;
constexpr uint64_t kClearAt = kLimit / 100 * 95;  // 99614720, exact
constexpr uint64_t kHigh = kLimit + kMiB;
constexpr uint64_t kLow = kLimit / 2;

static_assert(kClearAt * 100 == kLimit * 95, "95% of the limit must be an exact integer");

class MemoryGuardTest : public ::testing::Test {
 protected:
  MemoryGuardTest() : guard_(MakeGuard(&flag_)) {}

  std::unique_ptr<MemoryGuard> MakeGuard(std::atomic<bool>* flag) {
    return std::make_unique<MemoryGuard>(
        flag,
        [this]() -> std::optional<uint64_t> {
          int call = 0;
          {
            std::lock_guard lock(mu_);
            call = ++sample_calls_;
          }
          cv_.notify_all();
          if (script_) {
            return script_(call);
          }
          if (fail_.load()) {
            return std::nullopt;
          }
          return rss_.load();
        },
        [this]() {
          ++trim_calls_;
          std::lock_guard lock(mu_);
          cv_.notify_all();
        });
  }

  void WaitForSamples(int n) {
    std::unique_lock lock(mu_);
    ASSERT_TRUE(cv_.wait_for(lock, std::chrono::seconds(10), [&] { return sample_calls_ >= n; }));
  }

  void Tick(uint64_t rss) {
    rss_ = rss;
    guard_->TickForTest();
  }

  std::mutex mu_;
  std::condition_variable cv_;
  int sample_calls_ = 0;                                     // guarded by mu_
  std::function<std::optional<uint64_t>(int call)> script_;  // set before Start; overrides rss_/fail_
  std::atomic<bool> fail_{false};
  std::atomic<uint64_t> rss_{0};
  std::atomic<int> trim_calls_{0};
  std::atomic<bool> flag_{false};
  std::unique_ptr<MemoryGuard> guard_;
};

enum class Sample { kFail, kBelow95, kAt95, kAbove95By1, kBelowLimitBy1, kAtLimit, kAboveLimit };

uint64_t SampleBytes(Sample s) {
  switch (s) {
    case Sample::kBelow95:
      return kClearAt - kMiB;
    case Sample::kAt95:
      return kClearAt;
    case Sample::kAbove95By1:
      return kClearAt + 1;
    case Sample::kBelowLimitBy1:
      return kLimit - 1;
    case Sample::kAtLimit:
      return kLimit;
    case Sample::kAboveLimit:
      return kLimit + kMiB;
    case Sample::kFail:
      break;
  }
  return 0;
}

struct EvalCase {
  const char* label;
  bool limit_enabled;
  bool flag_before;
  Sample sample;
  bool flag_after;
};

// Full product of limit state x flag x sample (2 x 2 x 7); pairwise would save only half the rows.
const EvalCase kEvalCases[] = {
    {"disabled/clear/fail", false, false, Sample::kFail, false},
    {"disabled/clear/below95", false, false, Sample::kBelow95, false},
    {"disabled/clear/at95", false, false, Sample::kAt95, false},
    {"disabled/clear/above95+1", false, false, Sample::kAbove95By1, false},
    {"disabled/clear/limit-1", false, false, Sample::kBelowLimitBy1, false},
    {"disabled/clear/at_limit", false, false, Sample::kAtLimit, false},
    {"disabled/clear/above_limit", false, false, Sample::kAboveLimit, false},
    {"disabled/set/fail", false, true, Sample::kFail, false},
    {"disabled/set/below95", false, true, Sample::kBelow95, false},
    {"disabled/set/at95", false, true, Sample::kAt95, false},
    {"disabled/set/above95+1", false, true, Sample::kAbove95By1, false},
    {"disabled/set/limit-1", false, true, Sample::kBelowLimitBy1, false},
    {"disabled/set/at_limit", false, true, Sample::kAtLimit, false},
    {"disabled/set/above_limit", false, true, Sample::kAboveLimit, false},
    {"enabled/clear/fail", true, false, Sample::kFail, false},
    {"enabled/clear/below95", true, false, Sample::kBelow95, false},
    {"enabled/clear/at95", true, false, Sample::kAt95, false},
    {"enabled/clear/above95+1", true, false, Sample::kAbove95By1, false},
    {"enabled/clear/limit-1", true, false, Sample::kBelowLimitBy1, false},
    {"enabled/clear/at_limit", true, false, Sample::kAtLimit, true},
    {"enabled/clear/above_limit", true, false, Sample::kAboveLimit, true},
    {"enabled/set/fail", true, true, Sample::kFail, true},
    {"enabled/set/below95", true, true, Sample::kBelow95, false},
    {"enabled/set/at95", true, true, Sample::kAt95, false},
    {"enabled/set/above95+1", true, true, Sample::kAbove95By1, true},
    {"enabled/set/limit-1", true, true, Sample::kBelowLimitBy1, true},
    {"enabled/set/at_limit", true, true, Sample::kAtLimit, true},
    {"enabled/set/above_limit", true, true, Sample::kAboveLimit, true},
};

TEST_F(MemoryGuardTest, EvaluationTable) {
  for (const auto& c : kEvalCases) {
    SCOPED_TRACE(c.label);
    flag_ = c.flag_before;
    guard_->SetLimitBytes(c.limit_enabled ? kLimit : 0);
    fail_ = (c.sample == Sample::kFail);
    rss_ = SampleBytes(c.sample);
    int before = 0;
    {
      std::lock_guard lock(mu_);
      before = sample_calls_;
    }

    guard_->TickForTest();

    EXPECT_EQ(flag_.load(), c.flag_after);
    std::lock_guard lock(mu_);
    if (!c.limit_enabled) {
      EXPECT_EQ(sample_calls_, before) << "disabled guard must not sample";
    } else {
      EXPECT_EQ(sample_calls_, before + 1);
    }
  }
}

TEST_F(MemoryGuardTest, TrimRunsOnSetTickAndEveryThirtiethLimitedTick) {
  guard_->SetLimitBytes(kLimit);
  for (int i = 1; i <= 61; ++i) {
    Tick(kHigh);
    EXPECT_EQ(trim_calls_.load(), 1 + (i - 1) / 30) << "tick " << i;
  }
  EXPECT_TRUE(flag_.load());
}

TEST_F(MemoryGuardTest, TrimNeverRunsWhileNotLimited) {
  guard_->SetLimitBytes(kLimit);
  for (int i = 0; i < 100; ++i) {
    Tick(kLow);
  }
  EXPECT_EQ(trim_calls_.load(), 0);
  EXPECT_FALSE(flag_.load());
}

TEST_F(MemoryGuardTest, TrimCountRestartsAfterClearAndRelimit) {
  guard_->SetLimitBytes(kLimit);
  for (int i = 0; i < 20; ++i) {
    Tick(kHigh);
  }
  ASSERT_EQ(trim_calls_.load(), 1);

  Tick(kLow);
  ASSERT_FALSE(flag_.load());
  Tick(kLow);
  ASSERT_EQ(trim_calls_.load(), 1);

  Tick(kHigh);  // set tick: trims at once
  EXPECT_EQ(trim_calls_.load(), 2);
  for (int i = 0; i < 29; ++i) {
    Tick(kHigh);
  }
  EXPECT_EQ(trim_calls_.load(), 2);
  Tick(kHigh);  // set tick + 30
  EXPECT_EQ(trim_calls_.load(), 3);
}

TEST_F(MemoryGuardTest, LimitZeroResetsTrimCount) {
  guard_->SetLimitBytes(kLimit);
  for (int i = 0; i < 20; ++i) {
    Tick(kHigh);
  }
  ASSERT_EQ(trim_calls_.load(), 1);

  guard_->SetLimitBytes(0);
  guard_->TickForTest();
  ASSERT_FALSE(flag_.load());

  guard_->SetLimitBytes(kLimit);
  Tick(kHigh);
  EXPECT_EQ(trim_calls_.load(), 2);
  for (int i = 0; i < 29; ++i) {
    Tick(kHigh);
  }
  EXPECT_EQ(trim_calls_.load(), 2);
  Tick(kHigh);
  EXPECT_EQ(trim_calls_.load(), 3);
}

TEST_F(MemoryGuardTest, FailedSampleChangesNeitherFlagNorTrimCount) {
  guard_->SetLimitBytes(kLimit);
  for (int i = 0; i < 15; ++i) {
    Tick(kHigh);
  }
  ASSERT_EQ(trim_calls_.load(), 1);

  fail_ = true;
  for (int i = 0; i < 50; ++i) {
    guard_->TickForTest();
  }
  EXPECT_TRUE(flag_.load());
  EXPECT_EQ(trim_calls_.load(), 1);

  fail_ = false;
  // 15 successful ticks so far; the 31st successful one is the next trim.
  for (int i = 0; i < 15; ++i) {
    Tick(kHigh);
  }
  EXPECT_EQ(trim_calls_.load(), 1);
  Tick(kHigh);
  EXPECT_EQ(trim_calls_.load(), 2);
}

TEST_F(MemoryGuardTest, FailedSampleWhileClearLeavesFlagClear) {
  guard_->SetLimitBytes(kLimit);
  fail_ = true;
  rss_ = kHigh;
  guard_->TickForTest();
  EXPECT_FALSE(flag_.load());
  EXPECT_EQ(trim_calls_.load(), 0);
}

TEST_F(MemoryGuardTest, LimitChangeTakesEffectAtNextTick) {
  guard_->SetLimitBytes(kLimit);
  Tick(kLimit - 1);
  EXPECT_FALSE(flag_.load());

  guard_->SetLimitBytes(kLimit - 1);  // lowered to RSS: no effect until the tick
  EXPECT_FALSE(flag_.load());
  guard_->TickForTest();
  EXPECT_TRUE(flag_.load());
}

TEST_F(MemoryGuardTest, RaisingLimitClearsFlagOnlyBelowHysteresisBand) {
  guard_->SetLimitBytes(kLimit);
  Tick(kHigh);
  ASSERT_TRUE(flag_.load());

  // New limit just above RSS: rss*100 > limit*95, so the flag holds.
  guard_->SetLimitBytes(kHigh + 1);
  guard_->TickForTest();
  EXPECT_TRUE(flag_.load());

  // New limit 2x RSS: well under 95%, so the flag clears.
  guard_->SetLimitBytes(kHigh * 2);
  guard_->TickForTest();
  EXPECT_FALSE(flag_.load());
}

TEST_F(MemoryGuardTest, LimitZeroClearsSetFlagOnNextTick) {
  guard_->SetLimitBytes(kLimit);
  Tick(kHigh);
  ASSERT_TRUE(flag_.load());

  guard_->SetLimitBytes(0);
  EXPECT_TRUE(flag_.load());
  guard_->TickForTest();
  EXPECT_FALSE(flag_.load());
}

TEST_F(MemoryGuardTest, LoweringLimitBelowRssSetsFlag) {
  guard_->SetLimitBytes(kLimit * 2);
  Tick(kLimit);
  ASSERT_FALSE(flag_.load());

  guard_->SetLimitBytes(kLimit);
  guard_->TickForTest();
  EXPECT_TRUE(flag_.load());
}

TEST_F(MemoryGuardTest, SetLimitFromAnotherThreadWhileTicking) {
  rss_ = kLimit;
  std::atomic<bool> done{false};
  std::thread setter([&] {
    uint64_t limits[] = {0, kLimit, kLimit * 4, kLimit / 2};
    for (int i = 0; i < 2000; ++i) {
      guard_->SetLimitBytes(limits[i % 4]);
    }
    done = true;
  });
  while (!done.load()) {
    guard_->TickForTest();
  }
  setter.join();

  // Settled state is decided by the last limit written.
  guard_->SetLimitBytes(kLimit / 2);
  guard_->TickForTest();
  EXPECT_TRUE(flag_.load());
  guard_->SetLimitBytes(0);
  guard_->TickForTest();
  EXPECT_FALSE(flag_.load());
}

TEST_F(MemoryGuardTest, StartEvaluatesImmediately) {
  rss_ = kHigh;
  guard_->SetLimitBytes(kLimit);
  guard_->Start();
  WaitForSamples(1);
  guard_->Stop();
  EXPECT_TRUE(flag_.load());
  EXPECT_GE(trim_calls_.load(), 1);
}

TEST_F(MemoryGuardTest, WorkerTickSetsFlagAfterFirstSampleBelowLimit) {
  script_ = [](int call) -> std::optional<uint64_t> { return call == 1 ? kLow : kHigh; };
  guard_->SetLimitBytes(kLimit);
  guard_->Start();
  {
    // The trimmer runs right after the worker stores the flag, so it is the wake-up signal.
    std::unique_lock lock(mu_);
    ASSERT_TRUE(cv_.wait_for(lock, std::chrono::seconds(5), [&] { return flag_.load(); }));
    EXPECT_GE(sample_calls_, 2);
  }
  guard_->Stop();
  EXPECT_TRUE(flag_.load());
}

TEST_F(MemoryGuardTest, WorkerTickClearsFlagAfterSampleAtHysteresisBoundary) {
  script_ = [](int call) -> std::optional<uint64_t> { return call == 1 ? kHigh : kClearAt; };
  guard_->SetLimitBytes(kLimit);
  guard_->Start();
  // The third sample starts only after the second evaluation has finished.
  WaitForSamples(3);
  guard_->Stop();
  EXPECT_FALSE(flag_.load());
  EXPECT_EQ(trim_calls_.load(), 1);
}

TEST_F(MemoryGuardTest, StartWhileRunningIsNoOp) {
  guard_->SetLimitBytes(kLimit);
  guard_->Start();
  guard_->Start();
  WaitForSamples(1);
  guard_->Stop();
}

TEST_F(MemoryGuardTest, StopLeavesSetFlagSet) {
  rss_ = kHigh;
  guard_->SetLimitBytes(kLimit);
  guard_->Start();
  WaitForSamples(1);
  guard_->Stop();
  EXPECT_TRUE(flag_.load());
}

TEST_F(MemoryGuardTest, StopTwiceAndStopWithoutStart) {
  guard_->Stop();
  guard_->Start();
  guard_->Stop();
  guard_->Stop();
  EXPECT_FALSE(flag_.load());
}

TEST_F(MemoryGuardTest, DestructorStopsRunningGuard) {
  std::atomic<bool> local_flag{false};
  rss_ = kHigh;
  auto guard = MakeGuard(&local_flag);
  guard->SetLimitBytes(kLimit);
  guard->Start();
  WaitForSamples(1);
  guard.reset();
  EXPECT_TRUE(local_flag.load());
}

TEST_F(MemoryGuardTest, DefaultSamplerAndTrimmerTickWithoutCrash) {
  std::atomic<bool> flag{false};
  MemoryGuard guard(&flag);

  guard.SetLimitBytes(UINT64_MAX / 100);
  guard.TickForTest();
  EXPECT_FALSE(flag.load());

  guard.SetLimitBytes(0);
  guard.TickForTest();
  EXPECT_FALSE(flag.load());

  // A 1-byte limit exercises the default trimmer when sampling works.
  guard.SetLimitBytes(1);
  guard.TickForTest();
  guard.TickForTest();
}

}  // namespace
}  // namespace nvecd::server
