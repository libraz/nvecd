/**
 * @file quoted_value_test.cpp
 * @brief Tests for the quoted value routines the field parsers, the EXPLAIN encoder and the client share
 */

#include "utils/quoted_value.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace nvecd::utils {
namespace {

TEST(QuotedValueTest, AQuoteOpensOnlyAtTheStartOrAfterAnOpeningByte) {
  for (const char previous : {':', '=', '|', ',', '('}) {
    const std::string text = std::string("x") + previous + "\"y\"";
    EXPECT_TRUE(OpensQuoteAt(text, 2)) << previous;
  }
  for (const char previous : {'a', '7', '>', '<', '"', ' '}) {
    const std::string text = std::string("x") + previous + "\"y\"";
    EXPECT_FALSE(OpensQuoteAt(text, 2)) << previous;
  }
  EXPECT_TRUE(OpensQuoteAt("\"a\"", 0));
  EXPECT_FALSE(OpensQuoteAt("\"a\"", 0, /*opens_at_start=*/false));
  EXPECT_FALSE(OpensQuoteAt("abc", 0));
}

TEST(QuotedValueTest, UnquoteReadsEscapesAndRefusesTheRest) {
  auto plain = Unquote(R"x("red shoes")x");
  ASSERT_TRUE(plain.has_value());
  EXPECT_EQ(*plain, "red shoes");

  auto escaped = Unquote(R"x("a\"b\\c")x");
  ASSERT_TRUE(escaped.has_value());
  EXPECT_EQ(*escaped, "a\"b\\c");

  auto empty = Unquote(R"x("")x");
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(*empty, "");

  struct Row {
    const char* text;
    const char* message;
  };
  const Row refused[] = {
      {R"x("abc)x", "Unterminated quoted value"},          {R"x("abc\)x", "Unterminated quoted value"},
      {R"x("abc\")x", "Unterminated quoted value"},        {R"x("a\nb")x", "Invalid escape in quoted value"},
      {R"x("a"b)x", "Unexpected text after quoted value"}, {R"x("a""b")x", "Unexpected text after quoted value"},
  };
  for (const Row& row : refused) {
    auto result = Unquote(row.text);
    ASSERT_FALSE(result.has_value()) << row.text;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError) << row.text;
    EXPECT_EQ(result.error().message(), row.message) << row.text;
  }
}

TEST(QuotedValueTest, SplitKeepsDelimitersInsideAQuote) {
  EXPECT_EQ(SplitQuotedList("a,b,c", ","), (std::vector<std::string_view>{"a", "b", "c"}));
  EXPECT_EQ(SplitQuotedList(R"x(k:"a,b",j:1)x", ","), (std::vector<std::string_view>{R"x(k:"a,b")x", "j:1"}));
  EXPECT_EQ(SplitQuotedList(R"x("a|b"|c)x", "|"), (std::vector<std::string_view>{R"x("a|b")x", "c"}));
  EXPECT_EQ(SplitQuotedList(R"x("a\"|b"|c)x", "|"), (std::vector<std::string_view>{R"x("a\"|b")x", "c"}));

  // N delimiters give N + 1 elements, so an empty text is one empty element and "a||b" has an empty middle.
  EXPECT_EQ(SplitQuotedList("", ","), (std::vector<std::string_view>{""}));
  EXPECT_EQ(SplitQuotedList("a||b", "|"), (std::vector<std::string_view>{"a", "", "b"}));
  EXPECT_EQ(SplitQuotedList("a,", ","), (std::vector<std::string_view>{"a", ""}));

  // A quote that never closes runs to the end of the text.
  EXPECT_EQ(SplitQuotedList(R"x(k:"a,b)x", ","), (std::vector<std::string_view>{R"x(k:"a,b)x"}));
}

TEST(QuotedValueTest, ReadElementTakesAWholeQuotedValueOrPlainBytes) {
  auto quoted = ReadElement(R"x("007")x");
  ASSERT_TRUE(quoted.has_value());
  EXPECT_EQ(quoted->text, "007");
  EXPECT_TRUE(quoted->quoted);

  auto plain = ReadElement("007");
  ASSERT_TRUE(plain.has_value());
  EXPECT_EQ(plain->text, "007");
  EXPECT_FALSE(plain->quoted);

  auto inner = ReadElement(R"x(a"b")x");
  ASSERT_TRUE(inner.has_value());
  EXPECT_EQ(inner->text, R"x(a"b")x");
  EXPECT_FALSE(inner->quoted);

  auto after_operator = ReadElement(R"x("5")x", /*opens_at_start=*/false);
  ASSERT_TRUE(after_operator.has_value());
  EXPECT_EQ(after_operator->text, R"x("5")x");
  EXPECT_FALSE(after_operator->quoted);

  auto nested = ReadElement(R"x(k:"x")x");
  ASSERT_FALSE(nested.has_value());
  EXPECT_EQ(nested.error().message(), "Quoted value is not allowed here");

  auto trailing = ReadElement(R"x("a"b)x");
  ASSERT_FALSE(trailing.has_value());
  EXPECT_EQ(trailing.error().message(), "Unexpected text after quoted value");
}

TEST(QuotedValueTest, QuoteValueRoundTripsThroughUnquote) {
  for (const char* value : {"", "plain", "a b", "a|b", "a,b", "a\"b", "a\\b", "\"", "\\", "\\\"", "x\"y\\z"}) {
    const std::string quoted = QuoteValue(value);
    EXPECT_EQ(quoted.front(), '"') << value;
    EXPECT_EQ(quoted.back(), '"') << value;
    auto back = Unquote(quoted);
    ASSERT_TRUE(back.has_value()) << value;
    EXPECT_EQ(*back, value);
  }
  EXPECT_EQ(QuoteValue("a\"b\\c"), R"x("a\"b\\c")x");
}

TEST(QuotedValueTest, NeedsQuotingCoversTheBytesASeedListTreatsAsSyntax) {
  for (const char* id : {"", "a|b", "a\"b", "a\\b", "a,b", "|"}) {
    EXPECT_TRUE(NeedsQuoting(id)) << id;
  }
  for (const char* id : {"a", "item-1", "sku:42", "a b", "007"}) {
    EXPECT_FALSE(NeedsQuoting(id)) << id;
  }
}

TEST(QuotedValueTest, SeedListDecodesWhatTheEncoderWrites) {
  const std::vector<std::string> ids = {"plain", "a|b", "a\"b", "a\\b", "a,b", "", "sku:\"42\""};
  std::string encoded;
  for (size_t index = 0; index < ids.size(); ++index) {
    encoded += index == 0 ? "" : "|";
    encoded += NeedsQuoting(ids[index]) ? QuoteValue(ids[index]) : ids[index];
  }
  auto decoded = DecodeSeedList(encoded);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().message();
  EXPECT_EQ(*decoded, ids);

  auto malformed = DecodeSeedList(R"x(a|"b)x");
  ASSERT_FALSE(malformed.has_value());
  EXPECT_EQ(malformed.error().message(), "Unterminated quoted value");
}

}  // namespace
}  // namespace nvecd::utils
