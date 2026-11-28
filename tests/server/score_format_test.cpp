/**
 * @file score_format_test.cpp
 * @brief Tests for the score formatting policy shared by the TCP and HTTP surfaces
 */

#include "server/score_format.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <limits>
#include <string>

namespace nvecd::server {
namespace {

TEST(ScoreFormatTest, LargestFiniteFloatRoundTrips) {
  const float largest = std::numeric_limits<float>::max();
  for (const float score : {largest, -largest}) {
    const std::string text = FormatScore(score);
    EXPECT_EQ(text.substr(text.size() - 5), ".0000") << text;
    EXPECT_EQ(std::strtof(text.c_str(), nullptr), score) << text;
  }
  EXPECT_EQ(FormatScore(largest), "340282346638528859811704183484516925440.0000");
}

TEST(ScoreFormatTest, OrdinaryScoresKeepFourDecimals) {
  EXPECT_EQ(FormatScore(0.9245F), "0.9245");
  EXPECT_EQ(FormatScore(-1.5F), "-1.5000");
  EXPECT_EQ(FormatScore(10000.0F), "10000.0000");
  EXPECT_EQ(FormatScore(0.0F), "0.0000");
}

}  // namespace
}  // namespace nvecd::server
