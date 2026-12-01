/**
 * @file argument_validation_test.cpp
 * @brief Tests for the field validators shared by the TCP parser and HTTP handlers
 */

#include "server/argument_validation.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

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
  EXPECT_TRUE(IsValidSearchMode(kSearchModeEvents));
  EXPECT_TRUE(IsValidSearchMode(kSearchModeVectors));
  EXPECT_TRUE(IsValidSearchMode(kSearchModeFusion));
  EXPECT_FALSE(IsValidSearchMode("Fusion"));
  EXPECT_FALSE(IsValidSearchMode(""));
  EXPECT_FALSE(IsValidSearchMode("vector"));
}

TEST(ArgumentValidationTest, ParseOnOffAcceptsOnlyOnAndOff) {
  auto on = ParseOnOff("explain", "on");
  ASSERT_TRUE(on.has_value());
  EXPECT_TRUE(*on);
  auto off = ParseOnOff("explain", "off");
  ASSERT_TRUE(off.has_value());
  EXPECT_FALSE(*off);
  for (const char* text : {"ON", "Off", "1", "true", "", "yes", " on"}) {
    auto result = ParseOnOff("explain", text);
    ASSERT_FALSE(result.has_value()) << text;
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandSyntaxError);
    EXPECT_EQ(result.error().message(), std::string("Invalid explain value: ") + text + " (must be on or off)");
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
    EXPECT_EQ(result.error().code(), utils::ErrorCode::kCommandInvalidArgument);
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
    EXPECT_EQ(result.error().message(), std::string("Invalid seeds value: ") + text + " (must be between 1 and 10000)")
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

}  // namespace
}  // namespace nvecd::server
