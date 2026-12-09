/**
 * @file argument_validation_test.cpp
 * @brief Tests for the field validators shared by the TCP parser and HTTP handlers
 */

#include "server/argument_validation.h"

#include <gtest/gtest.h>

#include <limits>
#include <string>
#include <vector>

#include "similarity/similarity_result.h"

namespace nvecd::server {
namespace {

TEST(ArgumentValidationTest, LeadingPlusIsAcceptedOnce) {
  EXPECT_EQ(ParseDecimalInteger("+5"), 5);
  EXPECT_EQ(ParseDecimalInteger("-5"), -5);
  auto token = ParseIntegerToken("+5");
  ASSERT_TRUE(token.has_value());
  EXPECT_EQ(*token, 5);
}

TEST(ArgumentValidationTest, SecondSignAfterPlusIsRejected) {
  for (const char* text : {"+-5", "++5", "+-0"}) {
    EXPECT_FALSE(ParseDecimalInteger(text).has_value()) << text;
    EXPECT_FALSE(ParseIntegerToken(text).has_value()) << text;
    EXPECT_FALSE(ParseTopK(text, 0).has_value()) << text;
  }
}

TEST(ArgumentValidationTest, EventTypeIsCaseInsensitive) {
  EXPECT_EQ(ParseEventType("ADD"), events::EventType::ADD);
  EXPECT_EQ(ParseEventType("add"), events::EventType::ADD);
  EXPECT_EQ(ParseEventType("Set"), events::EventType::SET);
  EXPECT_EQ(ParseEventType("dEl"), events::EventType::DEL);
  EXPECT_FALSE(ParseEventType("").has_value());
  EXPECT_FALSE(ParseEventType("ADDS").has_value());
  EXPECT_FALSE(ParseEventType("REMOVE").has_value());
}

TEST(ArgumentValidationTest, SearchModesAreExactlyTheNamedSet) {
  EXPECT_TRUE(ParseSearchMode(similarity::kSearchModeEvents).has_value());
  EXPECT_TRUE(ParseSearchMode(similarity::kSearchModeVectors).has_value());
  EXPECT_TRUE(ParseSearchMode(similarity::kSearchModeFusion).has_value());
  EXPECT_FALSE(ParseSearchMode("Fusion").has_value());
  EXPECT_FALSE(ParseSearchMode("").has_value());
  EXPECT_FALSE(ParseSearchMode("vector").has_value());
  EXPECT_FALSE(ParseSearchMode(similarity::kSearchModePopularity).has_value());
}

TEST(ArgumentValidationTest, ParseOnOffAcceptsTheEightBooleanWordsInAnyCase) {
  for (const char* text : {"on", "ON", "true", "True", "yes", "YES", "1"}) {
    auto result = ParseOnOff("explain", text);
    ASSERT_TRUE(result.has_value()) << text;
    EXPECT_TRUE(*result) << text;
  }
  for (const char* text : {"off", "Off", "false", "FALSE", "no", "No", "0"}) {
    auto result = ParseOnOff("explain", text);
    ASSERT_TRUE(result.has_value()) << text;
    EXPECT_FALSE(*result) << text;
  }
  for (const char* text : {"2", "", "y", "t", " on", "on ", "onn", "-1"}) {
    auto result = ParseOnOff("explain", text);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument);
    EXPECT_EQ(result.error().message(),
              std::string("Invalid explain value: ") + text + " (must be true, false, on, off, yes, no, 1 or 0)");
  }
}

TEST(ArgumentValidationTest, IntegerTokenErrorsShareOneText) {
  for (const char* text : {"abc", "5x", "", "1.5"}) {
    auto result = ParseIntegerToken(text);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument) << text;
    EXPECT_EQ(result.error().message(), std::string("Invalid integer: ") + text) << text;
  }
}

TEST(ArgumentValidationTest, OptionEffectFollowsTheEffectiveMode) {
  // Arguments: effective mode, adaptive, events_norm, fusion_method given.
  for (const char* mode : {"fusion", "events", "vectors"}) {
    EXPECT_TRUE(ValidateOptionEffect(mode, false, false, false, OptionSurface::kTcp).has_value()) << mode;
  }
  EXPECT_TRUE(ValidateOptionEffect("fusion", true, true, true, OptionSurface::kTcp).has_value());
  EXPECT_TRUE(ValidateOptionEffect("events", false, true, false, OptionSurface::kTcp).has_value());

  struct Row {
    const char* mode;
    bool adaptive;
    bool events_norm;
    bool fusion_method;
    const char* tcp;
    const char* http;
  };
  const Row rows[] = {
      {"events", true, false, false, "adaptive= applies only to mode=fusion", "adaptive applies only to mode fusion"},
      {"vectors", true, false, false, "adaptive= applies only to mode=fusion", "adaptive applies only to mode fusion"},
      {"events", false, false, true, "fusion_method= applies only to mode=fusion",
       "fusion_method applies only to mode fusion"},
      {"vectors", false, false, true, "fusion_method= applies only to mode=fusion",
       "fusion_method applies only to mode fusion"},
      {"vectors", false, true, false, "events_norm= applies only to mode=events or mode=fusion",
       "events_norm applies only to mode events or mode fusion"},
      // Checked in the order adaptive, events_norm, fusion_method.
      {"vectors", true, true, true, "adaptive= applies only to mode=fusion", "adaptive applies only to mode fusion"},
      {"vectors", false, true, true, "events_norm= applies only to mode=events or mode=fusion",
       "events_norm applies only to mode events or mode fusion"},
      {"events", false, true, true, "fusion_method= applies only to mode=fusion",
       "fusion_method applies only to mode fusion"},
  };
  for (const Row& row : rows) {
    SCOPED_TRACE(std::string(row.mode) + (row.adaptive ? " adaptive" : "") + (row.events_norm ? " events_norm" : "") +
                 (row.fusion_method ? " fusion_method" : ""));
    auto tcp = ValidateOptionEffect(row.mode, row.adaptive, row.events_norm, row.fusion_method, OptionSurface::kTcp);
    ASSERT_FALSE(tcp.has_value());
    EXPECT_EQ(tcp.error().code(), utils::ErrorCode::kCommandSyntaxError);
    EXPECT_EQ(tcp.error().message(), row.tcp);
    auto http = ValidateOptionEffect(row.mode, row.adaptive, row.events_norm, row.fusion_method, OptionSurface::kHttp);
    ASSERT_FALSE(http.has_value());
    EXPECT_EQ(http.error().code(), utils::ErrorCode::kCommandSyntaxError);
    EXPECT_EQ(http.error().message(), row.http);
  }
}

TEST(ArgumentValidationTest, ExcludeListRules) {
  auto ok = ParseExcludeList("a|b|c");
  ASSERT_TRUE(ok.has_value());
  EXPECT_EQ(*ok, (std::vector<std::string>{"a", "b", "c"}));

  auto dup = ParseExcludeList("b|a|b|a|c");
  ASSERT_TRUE(dup.has_value());
  EXPECT_EQ(*dup, (std::vector<std::string>{"b", "a", "c"}));

  const auto join = [](size_t count) {
    std::string text;
    for (size_t i = 0; i < count; ++i) {
      text += (i == 0 ? "" : "|") + std::string("id") + std::to_string(i);
    }
    return text;
  };
  auto max = ParseExcludeList(join(utils::kMaxExcludeIds));
  ASSERT_TRUE(max.has_value());
  EXPECT_EQ(max->size(), utils::kMaxExcludeIds);
  auto one = ParseExcludeList("x");
  ASSERT_TRUE(one.has_value());
  EXPECT_EQ(one->size(), 1U);

  // The limit counts entries before duplicates are collapsed.
  std::string repeated = "dup";
  for (size_t i = 1; i < utils::kMaxExcludeIds; ++i) {
    repeated += "|dup";
  }
  auto collapsed = ParseExcludeList(repeated);
  ASSERT_TRUE(collapsed.has_value());
  EXPECT_EQ(collapsed->size(), 1U);
  auto too_many = ParseExcludeList(repeated + "|dup");
  ASSERT_FALSE(too_many.has_value());
  EXPECT_EQ(too_many.error().code(), utils::ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(too_many.error().message(), "exclude accepts at most 10000 IDs, got 10001");

  for (const char* text : {"a||b", "a|", "|a", "|"}) {
    auto result = ParseExcludeList(text);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandSyntaxError);
    EXPECT_EQ(result.error().message(), "exclude contains an empty ID") << text;
  }

  auto bad_id = ParseExcludeList("a|b\tc");
  ASSERT_FALSE(bad_id.has_value());
  EXPECT_EQ(bad_id.error().code(), utils::ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(bad_id.error().message(), ValidateItemId("b\tc").error().message());
  EXPECT_EQ(ValidateItemId("b\tc").error().code(), utils::ErrorCode::kCommandInvalidArgument);
}

TEST(ArgumentValidationTest, EmptyExcludeMeansNoExclusion) {
  auto none = ValidateExcludeIds({});
  ASSERT_TRUE(none.has_value());
  EXPECT_TRUE(none->empty());

  auto text = ParseExcludeList("");
  ASSERT_TRUE(text.has_value());
  EXPECT_TRUE(text->empty());
}

TEST(ArgumentValidationTest, AcceptsTenThousandExcludeIdsAndRejectsOneMore) {
  ASSERT_EQ(utils::kMaxExcludeIds, 10000U);
  std::vector<std::string> ids;
  for (size_t i = 0; i < utils::kMaxExcludeIds; ++i) {
    ids.push_back("id" + std::to_string(i));
  }
  auto at_limit = ValidateExcludeIds(ids);
  ASSERT_TRUE(at_limit.has_value());
  EXPECT_EQ(at_limit->size(), 10000U);

  ids.push_back("one_more");
  auto over = ValidateExcludeIds(ids);
  ASSERT_FALSE(over.has_value());
  EXPECT_EQ(over.error().code(), utils::ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(over.error().message(), "exclude accepts at most 10000 IDs, got 10001");

  auto one = ValidateExcludeIds({"x"});
  ASSERT_TRUE(one.has_value());
  EXPECT_EQ(one->size(), 1U);
}

TEST(ArgumentValidationTest, DiversifyRules) {
  auto ok = ParseDiversify("group:1", 100);
  ASSERT_TRUE(ok.has_value());
  EXPECT_EQ(ok->field, "group");
  EXPECT_EQ(ok->limit, 1);
  auto top = ParseDiversify("group:100", 100);
  ASSERT_TRUE(top.has_value());
  EXPECT_EQ(top->limit, 100);
  auto unbounded = ParseDiversify("group:1000000", 0);
  ASSERT_TRUE(unbounded.has_value());
  EXPECT_EQ(unbounded->limit, 1000000);

  for (const char* text :
       {"group", "", ":3", "group:", "group:x", "group:1.5", "a:b:3", "a,b:3", "a=b:3", "a<b:3", "a>b:3", "a!b:3"}) {
    auto result = ParseDiversify(text, 100);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument);
    EXPECT_EQ(result.error().message(), std::string("Invalid diversify value: ") + text + " (expected <field>:<n>)")
        << text;
  }

  for (const char* limit : {"0", "-1", "101", "99999999999999999999"}) {
    auto result = ParseDiversify(std::string("group:") + limit, 100);
    ASSERT_FALSE(result.has_value()) << limit;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument);
    EXPECT_EQ(result.error().message(), std::string("diversify limit ") + limit + " is out of range (1 to 100)");
  }
  EXPECT_FALSE(ParseDiversify("group:0", 0).has_value());

  auto typed = ValidateDiversify("group", 5, 100);
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->field, "group");
  EXPECT_EQ(typed->limit, 5);
  EXPECT_EQ(ValidateDiversify("group", 101, 100).error().message(), "diversify limit 101 is out of range (1 to 100)");
  EXPECT_EQ(ValidateDiversify("", 5, 100).error().message(), "Invalid diversify value: :5 (expected <field>:<n>)");
  EXPECT_FALSE(ValidateDiversify("a:b", 5, 100).has_value());
}

TEST(ArgumentValidationTest, SeedsRules) {
  for (const char* text : {"1", "10000", "+7"}) {
    EXPECT_TRUE(ParseSeeds(text).has_value()) << text;
  }
  EXPECT_EQ(*ParseSeeds("1"), 1);
  EXPECT_EQ(*ParseSeeds("10000"), utils::kMaxRecSeeds);
  for (const char* text : {"0", "-1", "10001", "2147483648", "4294967296", "1.5", "abc", "", "99999999999999999999"}) {
    auto result = ParseSeeds(text);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument);
    EXPECT_EQ(result.error().message(),
              std::string("Invalid max_seeds value: ") + text + " (must be between 1 and 10000)")
        << text;
  }
  EXPECT_TRUE(ValidateSeeds(10000).has_value());
  EXPECT_FALSE(ValidateSeeds(10001).has_value());
  EXPECT_FALSE(ValidateSeeds(0).has_value());
}

TEST(ArgumentValidationTest, ContextIdRules) {
  EXPECT_TRUE(ValidateContextId("user123").has_value());
  auto empty = ValidateContextId("");
  ASSERT_FALSE(empty.has_value());
  EXPECT_EQ(empty.error().code(), utils::ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(empty.error().message(), "Context cannot be empty");
  auto blank = ValidateContextId("a b");
  ASSERT_FALSE(blank.has_value());
  EXPECT_EQ(blank.error().code(), utils::ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(blank.error().message(), "Context must not contain whitespace or control characters");
  EXPECT_FALSE(ValidateContextId("a\x7f").has_value());
}

TEST(ArgumentValidationTest, EventsNormRules) {
  for (const char* text : {"none", "popularity"}) {
    auto result = ParseEventsNorm(text);
    ASSERT_TRUE(result.has_value()) << text;
    EXPECT_EQ(*result, text);
  }
  EXPECT_EQ(*ParseEventsNorm(kEventsNormNone), "none");
  EXPECT_EQ(*ParseEventsNorm(kEventsNormPopularity), "popularity");

  for (const char* text : {"", "0", "nan", "p", "Popularity", "NONE", "none ", "on", "1", "\xe4\xba\xba\xe6\xb0\x97"}) {
    auto result = ParseEventsNorm(text);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument);
    EXPECT_EQ(result.error().message(),
              std::string("Invalid events_norm value: ") + text + " (must be none or popularity)")
        << text;
  }
}

TEST(ArgumentValidationTest, FusionMethodRules) {
  for (const char* text : {"linear", "rrf"}) {
    auto result = ParseFusionMethod(text);
    ASSERT_TRUE(result.has_value()) << text;
    EXPECT_EQ(*result, text);
  }
  EXPECT_EQ(*ParseFusionMethod(kFusionLinear), "linear");
  EXPECT_EQ(*ParseFusionMethod(kFusionRrf), "rrf");

  for (const char* text : {"", "0", "1", "on", "nan", "r", "RRF", "Linear", "rrf ", "\xe4\xba\xba\xe6\xb0\x97"}) {
    auto result = ParseFusionMethod(text);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument);
    EXPECT_EQ(result.error().message(),
              std::string("Invalid fusion_method value: ") + text + " (must be linear or rrf)")
        << text;
  }
}

TEST(ArgumentValidationTest, ExploreRules) {
  constexpr float kFloatMax = std::numeric_limits<float>::max();
  struct AcceptRow {
    const char* text;
    double ratio;
    float max_popularity;
  };
  const AcceptRow accepted[] = {
      {"0:0", 0.0, 0.0F},
      {"-0:-0", 0.0, 0.0F},
      {"1:0", 1.0, 0.0F},
      {"0.5:2", 0.5, 2.0F},
      {"0.25:1234567", 0.25, 1234567.0F},
      {"+0.1:.5", 0.1, 0.5F},
      {"0:2147483648", 0.0, 2147483648.0F},
      {"0:4294967296", 0.0, 4294967296.0F},
      {"1:3.4028234663852886e38", 1.0, kFloatMax},
      {"0.1:1e-46", 0.1, 0.0F},
  };
  for (const auto& row : accepted) {
    auto result = ParseExplore(row.text);
    ASSERT_TRUE(result.has_value()) << row.text;
    EXPECT_EQ(result->ratio, row.ratio) << row.text;
    EXPECT_EQ(result->max_popularity, row.max_popularity) << row.text;
  }
  // The ratio keeps its double value instead of being narrowed to float.
  EXPECT_EQ(ParseExplore("0.1:5")->ratio, 0.1);
  EXPECT_NE(ParseExplore("0.1:5")->ratio, static_cast<double>(0.1F));

  for (const char* text :
       {"", "0.1", "0.1:", ":5", ":", "nan:1", "inf:1", "0.1:inf", "0.1:nan", "on:5", "0.1:off", "0.1:5:1",
        "::", "5.:", "0x1:5", "1e999:5", "0.1:1e999", "0.1: 5", "\xef\xbc\x90.\xef\xbc\x91:5"}) {
    auto result = ParseExplore(text);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument);
    EXPECT_EQ(result.error().message(),
              std::string("Invalid explore value: ") + text + " (expected <ratio>:<max_popularity>)")
        << text;
  }

  struct RejectRow {
    const char* text;
    const char* message;
  };
  const RejectRow rejected[] = {
      {"-0.0001:5", "explore ratio -0.0001 is out of range (0 to 1)"},
      {"1.0001:5", "explore ratio 1.0001 is out of range (0 to 1)"},
      {"1.00000001:5", "explore ratio 1.00000001 is out of range (0 to 1)"},
      {"-1e-46:5", "explore ratio -1e-46 is out of range (0 to 1)"},
      {"2147483648:5", "explore ratio 2147483648 is out of range (0 to 1)"},
      {"4294967296:5", "explore ratio 4294967296 is out of range (0 to 1)"},
      {"5.:1", "explore ratio 5. is out of range (0 to 1)"},
      {"-1:5", "explore ratio -1 is out of range (0 to 1)"},
      {"0.1:-1", "explore max_popularity -1 is out of range (0 or greater)"},
      {"0.1:-0.5", "explore max_popularity -0.5 is out of range (0 or greater)"},
      {"0.1:-1e-46", "explore max_popularity -1e-46 is out of range (0 or greater)"},
      {"0.1:1e39", "explore max_popularity exceeds the finite float range"},
      {"0.1:3.4028236e38", "explore max_popularity exceeds the finite float range"},
      {"2:-1", "explore ratio 2 is out of range (0 to 1)"},
  };
  for (const auto& row : rejected) {
    auto result = ParseExplore(row.text);
    ASSERT_FALSE(result.has_value()) << row.text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument) << row.text;
    EXPECT_EQ(result.error().message(), row.message) << row.text;
  }

  // The typed validator takes the caller's spelling and checks in double.
  auto typed = ValidateExplore(0.5, 3.0, "0.5", "3.0");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->ratio, 0.5);
  EXPECT_EQ(typed->max_popularity, 3.0F);
  EXPECT_EQ(ValidateExplore(1.0001, 0.0, "1.0001", "0").error().message(),
            "explore ratio 1.0001 is out of range (0 to 1)");
  EXPECT_EQ(ValidateExplore(0.5, -1.0, "0.5", "-1.0").error().message(),
            "explore max_popularity -1.0 is out of range (0 or greater)");
  EXPECT_EQ(ValidateExplore(0.5, 1e39, "0.5", "1e39").error().message(),
            "explore max_popularity exceeds the finite float range");
  EXPECT_FALSE(ValidateExplore(1.00000001, 0.0, "1.00000001", "0").has_value());
}

}  // namespace
}  // namespace nvecd::server
