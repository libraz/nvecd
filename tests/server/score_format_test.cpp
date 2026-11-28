/**
 * @file score_format_test.cpp
 * @brief Tests for the score formatting policy shared by the TCP and HTTP surfaces
 */

#include "server/score_format.h"

#include <gtest/gtest.h>

#include <cmath>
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

TEST(ScoreFormatTest, RoundScoreEqualsTheValueOfTheFormattedText) {
  // Exact binary midpoints are where a second rounding rule would disagree with the text.
  const float largest = std::numeric_limits<float>::max();
  for (const float score : {0.03125F, 0.09375F, 0.15625F, 0.46875F, 0.53125F, -0.03125F, -0.15625F, 1e-5F, -1e-5F,
                            0.9245F, 1.0F, 0.0F, largest, -largest}) {
    const std::string text = FormatScore(score);
    EXPECT_EQ(RoundScore(score), std::strtod(text.c_str(), nullptr)) << score << " -> " << text;
  }
  EXPECT_EQ(FormatScore(0.03125F), "0.0312");
  EXPECT_EQ(RoundScore(0.03125F), 0.0312);
}

TEST(ScoreFormatTest, RoundScoreKeepsNonFiniteScores) {
  EXPECT_TRUE(std::isnan(RoundScore(std::numeric_limits<float>::quiet_NaN())));
  EXPECT_EQ(RoundScore(std::numeric_limits<float>::infinity()), std::numeric_limits<double>::infinity());
  EXPECT_EQ(RoundScore(-std::numeric_limits<float>::infinity()), -std::numeric_limits<double>::infinity());
}

}  // namespace
}  // namespace nvecd::server
