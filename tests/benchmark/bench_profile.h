/**
 * @file bench_profile.h
 * @brief Size profile and figure recording shared by the benchmark binaries
 *
 * NVECD_BENCH_PROFILE selects the sizes a case runs at: quick (the default) keeps the whole suite
 * to a few minutes, full keeps the sizes the published figures were measured at. An unknown value
 * fails the test. Figures go to stdout and to gtest properties, so --gtest_output=json carries them;
 * a figure recorded with RecordDetail is kept out of the one-screen run summary.
 */

#pragma once

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace nvecd::benchmark {

enum class Profile : uint8_t { kQuick, kFull };

/// Key prefix of a figure the run summary leaves out.
constexpr const char* kDetailPrefix = "detail.";

inline const char* ProfileName(Profile profile) {
  return profile == Profile::kFull ? "full" : "quick";
}

/// Reads NVECD_BENCH_PROFILE (unset or empty is quick), prints and records it; an unknown value fails the test.
inline bool ReadProfile(Profile& out) {
  const char* raw = std::getenv("NVECD_BENCH_PROFILE");
  out = Profile::kQuick;
  if (raw != nullptr && *raw != '\0') {
    if (std::strcmp(raw, "full") == 0) {
      out = Profile::kFull;
    } else if (std::strcmp(raw, "quick") != 0) {
      ADD_FAILURE() << "NVECD_BENCH_PROFILE=" << raw << " is not quick or full";
      return false;
    }
  }
  std::cout << "profile=" << ProfileName(out) << '\n';
  ::testing::Test::RecordProperty("profile", ProfileName(out));
  return true;
}

/// The size @p profile runs at.
template <typename T>
T BySize(Profile profile, T quick, T full) {
  return profile == Profile::kFull ? full : quick;
}

/// Whole numbers without a fraction, everything else to three decimals.
inline std::string FormatFigure(double value) {
  char buffer[32];
  const bool whole = std::fabs(value) < 1e15 && value == std::floor(value);
  std::snprintf(buffer, sizeof(buffer), whole ? "%.0f" : "%.3f", value);
  return buffer;
}

/// Records a figure shown in the run summary.
inline void RecordFigure(const std::string& key, double value) {
  ::testing::Test::RecordProperty(key, FormatFigure(value));
}

/// Records a figure kept in the JSON output only, such as one point of a curve.
inline void RecordDetail(const std::string& key, double value) {
  ::testing::Test::RecordProperty(kDetailPrefix + key, FormatFigure(value));
}

/// Prints and records a size the case ran at, kept out of the run summary.
inline void RecordSize(const std::string& key, uint64_t value) {
  std::cout << key << '=' << value << '\n';
  RecordDetail(key, static_cast<double>(value));
}

}  // namespace nvecd::benchmark
