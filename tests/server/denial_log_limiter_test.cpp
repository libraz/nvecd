/**
 * @file denial_log_limiter_test.cpp
 * @brief Which refusals of a window are logged and how many are held back
 */

#include "server/denial_log_limiter.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

namespace {

using nvecd::server::DenialLogLimiter;
using Clock = DenialLogLimiter::Clock;

constexpr auto kInterval = std::chrono::seconds(60);

TEST(DenialLogLimiter, LogsAnAddressOncePerWindow) {
  DenialLogLimiter limiter;
  const auto start = Clock::now();
  const auto first = limiter.RecordAt("10.0.0.1", start);
  EXPECT_TRUE(first.should_log);
  EXPECT_EQ(first.suppressed_count, 0U);
  EXPECT_FALSE(limiter.RecordAt("10.0.0.1", start + std::chrono::seconds(1)).should_log);
  // Another address in the same window still gets its line.
  EXPECT_TRUE(limiter.RecordAt("10.0.0.2", start + std::chrono::seconds(2)).should_log);
}

TEST(DenialLogLimiter, LogsAtMostTenAddressesPerWindow) {
  DenialLogLimiter limiter;
  const auto start = Clock::now();
  for (int i = 0; i < 10; ++i) {  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    EXPECT_TRUE(limiter.RecordAt("10.0.0." + std::to_string(i), start).should_log) << i;
  }
  EXPECT_FALSE(limiter.RecordAt("10.0.0.10", start).should_log);
}

TEST(DenialLogLimiter, TheNextWindowsFirstLineCarriesTheHeldBackCountThenItStartsAgain) {
  DenialLogLimiter limiter;
  const auto start = Clock::now();
  ASSERT_TRUE(limiter.RecordAt("10.0.0.1", start).should_log);
  EXPECT_FALSE(limiter.RecordAt("10.0.0.1", start).should_log);
  EXPECT_FALSE(limiter.RecordAt("10.0.0.1", start).should_log);

  const auto next = limiter.RecordAt("10.0.0.1", start + kInterval);
  EXPECT_TRUE(next.should_log);
  EXPECT_EQ(next.suppressed_count, 2U);
  // The count went out with that line; the next address of the window reports none.
  const auto other = limiter.RecordAt("10.0.0.2", start + kInterval);
  EXPECT_TRUE(other.should_log);
  EXPECT_EQ(other.suppressed_count, 0U);
}

TEST(DenialLogLimiter, AWindowWithNothingHeldBackReportsZero) {
  DenialLogLimiter limiter;
  const auto start = Clock::now();
  ASSERT_TRUE(limiter.RecordAt("10.0.0.1", start).should_log);
  const auto next = limiter.RecordAt("10.0.0.1", start + kInterval);
  EXPECT_TRUE(next.should_log);
  EXPECT_EQ(next.suppressed_count, 0U);
}

}  // namespace
