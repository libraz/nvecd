/**
 * @file command_parser_test.cpp
 * @brief Tests for command parser
 */

#include "server/command_parser.h"

#include <gtest/gtest.h>

#include <string>
#include <variant>

using namespace nvecd::server;
using namespace nvecd::utils;

// EVENT command tests
TEST(CommandParserTest, ParseEvent_Valid) {
  auto result = ParseCommand("EVENT user123 ADD item456 95");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kEvent);
  EXPECT_EQ(result->ctx, "user123");
  EXPECT_EQ(result->id, "item456");
  EXPECT_EQ(result->score, 95);
  EXPECT_EQ(result->event_type, nvecd::events::EventType::ADD);
}

TEST(CommandParserTest, ParseEvent_MissingArgs) {
  auto result = ParseCommand("EVENT user123");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, RejectsEmbeddedNulInsteadOfSilentlyTruncating) {
  std::string request = "EVENT ctx ADD item 1";
  request.push_back('\0');
  request += " VECSET hidden 1 0";
  auto result = ParseCommand(request);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, RejectsMultilineCommandInsteadOfIgnoringTrailingPayload) {
  auto result = ParseCommand("VECSET item 1 0\nVECSET hidden 1 1");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseEvent_InvalidScore) {
  auto result = ParseCommand("EVENT user123 ADD item456 abc");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidArgument);
}

TEST(CommandParserTest, ParseEvent_NegativeScoreRejected) {
  auto result = ParseCommand("EVENT user123 ADD item456 -5");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kEventInvalidScore);
}

TEST(CommandParserTest, ParseEvent_ScoreAboveMaxRejected) {
  auto result = ParseCommand("EVENT user123 SET item456 101");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kEventInvalidScore);
}

TEST(CommandParserTest, ParseEvent_BoundaryScoresAccepted) {
  auto low = ParseCommand("EVENT user123 ADD item456 0");
  ASSERT_TRUE(low.has_value());
  EXPECT_EQ(low->score, 0);

  auto high = ParseCommand("EVENT user123 ADD item456 100");
  ASSERT_TRUE(high.has_value());
  EXPECT_EQ(high->score, 100);
}

// VECSET command tests
TEST(CommandParserTest, ParseVecset_Valid) {
  auto result = ParseCommand("VECSET item123 0.1 0.2 0.3 0.4");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kVecset);
  EXPECT_EQ(result->id, "item123");
  EXPECT_EQ(result->dimension, 4);
  ASSERT_EQ(result->vector.size(), 4);
  EXPECT_FLOAT_EQ(result->vector[0], 0.1f);
  EXPECT_FLOAT_EQ(result->vector[1], 0.2f);
  EXPECT_FLOAT_EQ(result->vector[2], 0.3f);
  EXPECT_FLOAT_EQ(result->vector[3], 0.4f);
}

TEST(CommandParserTest, ParseVecset_DimensionMismatch) {
  // Dimension is now auto-detected, so this test is not applicable
  // We test with minimum floats requirement instead
  auto result = ParseCommand("VECSET item123");  // Missing floats
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseVecset_MissingVector) {
  auto result = ParseCommand("VECSET item123");  // No floats
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseVecset_RejectsNonFiniteFloat) {
  auto result = ParseCommand("VECSET item123 1.0 nan");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidVector);

  result = ParseCommand("VECSET item123 1.0 inf");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidVector);
}

TEST(CommandParserTest, ParseVecdel_ValidAndRejectsMissingId) {
  auto result = ParseCommand("VECDEL item123");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kVecdel);
  EXPECT_EQ(result->id, "item123");

  result = ParseCommand("VECDEL");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseItemdel) {
  auto result = ParseCommand("ITEMDEL item123");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kItemdel);
  EXPECT_EQ(result->id, "item123");

  result = ParseCommand("itemdel item123\r\n");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kItemdel);
  EXPECT_EQ(ClassifyRequest("ITEMDEL"), CommandType::kItemdel);
}

TEST(CommandParserTest, ParseItemdelRejectsWrongArity) {
  for (const char* request : {"ITEMDEL", "ITEMDEL a b"}) {
    auto result = ParseCommand(request);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError) << request;
    EXPECT_EQ(result.error().message(), "ITEMDEL requires 1 argument: <id>") << request;
  }
}

TEST(CommandParserTest, ParseCtxdel) {
  auto result = ParseCommand("CTXDEL user123");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kCtxdel);
  EXPECT_EQ(result->ctx, "user123");
  EXPECT_TRUE(result->id.empty());

  result = ParseCommand("ctxdel user123\r\n");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kCtxdel);
  EXPECT_EQ(ClassifyRequest("CTXDEL"), CommandType::kCtxdel);
}

TEST(CommandParserTest, ParseCtxdelRejectsWrongArity) {
  for (const char* request : {"CTXDEL", "CTXDEL a b"}) {
    auto result = ParseCommand(request);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError) << request;
    EXPECT_EQ(result.error().message(), "CTXDEL requires 1 argument: <ctx>") << request;
  }
}

TEST(CommandParserTest, ParseCtxdelAppliesTheContextIdRule) {
  auto result = ParseCommand("CTXDEL a\x01");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(result.error().message(), ValidateContextId("a\x01").error().message());
}

TEST(CommandParserTest, ParseCtxget) {
  auto result = ParseCommand("CTXGET user123");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kCtxget);
  EXPECT_EQ(result->ctx, "user123");
  EXPECT_TRUE(result->id.empty());

  result = ParseCommand("ctxget user123\r\n");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kCtxget);
  EXPECT_EQ(ClassifyRequest("CTXGET"), CommandType::kCtxget);
}

TEST(CommandParserTest, ParseCtxgetAcceptsZeroAsAContextName) {
  auto result = ParseCommand("CTXGET 0");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->ctx, "0");
}

TEST(CommandParserTest, ParseCtxgetRejectsWrongArity) {
  for (const char* request : {"CTXGET", "CTXGET  ", "CTXGET a b"}) {
    auto result = ParseCommand(request);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError) << request;
    EXPECT_EQ(result.error().message(), "CTXGET requires 1 argument: <ctx>") << request;
  }
}

TEST(CommandParserTest, ParseCtxgetAppliesTheContextIdRule) {
  auto result = ParseCommand("CTXGET a\x01");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(result.error().message(), ValidateContextId("a\x01").error().message());
}

TEST(CommandParserTest, ParseCtxgetAcceptsANonAsciiContextName) {
  auto result = ParseCommand("CTXGET \xE3\x81\x82");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kCtxget);
  EXPECT_EQ(result->ctx, "\xE3\x81\x82");
}

// METASET command tests
TEST(CommandParserTest, ParseMetaset_Valid) {
  auto result = ParseCommand("METASET item123 category:electronics,active:true");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kMetaset);
  EXPECT_EQ(result->id, "item123");
  ASSERT_TRUE(result->metadata.has_value());
  EXPECT_EQ(result->metadata->size(), 2u);
  EXPECT_EQ(std::get<std::string>(result->metadata->at("category")), "electronics");
  EXPECT_TRUE(std::get<bool>(result->metadata->at("active")));
}

TEST(CommandParserTest, ParseMetaset_RejectsAnythingButEqualityPairs) {
  for (const char* request : {"METASET x price>10", "METASET x price<=10", "METASET x k!=v", "METASET x k=in(a|b)",
                              "METASET x ,", "METASET x ,,,"}) {
    auto result = ParseCommand(request);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidArgument) << request;
  }
}

TEST(CommandParserTest, ParseMetaset_MissingArgs) {
  auto result = ParseCommand("METASET item123");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

// SIM command tests
TEST(CommandParserTest, ParseSim_Basic) {
  auto result = ParseCommand("SIM item123 10");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kSim);
  EXPECT_EQ(result->id, "item123");
  EXPECT_EQ(result->top_k, 10);
  EXPECT_EQ(result->mode, "fusion");  // Default mode
}

TEST(CommandParserTest, ParseSim_WithMode) {
  auto result = ParseCommand("SIM item123 20 mode=events");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kSim);
  EXPECT_EQ(result->id, "item123");
  EXPECT_EQ(result->top_k, 20);
  EXPECT_EQ(result->mode, "events");
}

TEST(CommandParserTest, ParseSim_TopKExceedsMaxRejected) {
  auto result = ParseCommand("SIM item123 200", /*max_top_k=*/100);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidTopK);
}

TEST(CommandParserTest, ParseSim_TopKWithinMaxAccepted) {
  auto result = ParseCommand("SIM item123 100", /*max_top_k=*/100);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->top_k, 100);
}

TEST(CommandParserTest, ParseSim_TopKZeroRejected) {
  auto result = ParseCommand("SIM item123 0");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidTopK);
}

TEST(CommandParserTest, ParseSim_TopKNegativeRejected) {
  auto result = ParseCommand("SIM item123 -1");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidTopK);
}

TEST(CommandParserTest, ParseSimv_TopKExceedsMaxRejected) {
  auto result = ParseCommand("SIMV 200 0.1 0.2", /*max_top_k=*/100);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidTopK);
}

// SIMV carries the same top_k bounds as SIM. Both ends are pinned on this
// command too, so the two commands cannot drift apart if either grows its own
// argument handling.
TEST(CommandParserTest, ParseSimv_TopKZeroRejected) {
  auto result = ParseCommand("SIMV 0 0.1 0.2");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidTopK);
}

TEST(CommandParserTest, ParseSimv_TopKNegativeRejected) {
  auto result = ParseCommand("SIMV -1 0.1 0.2");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidTopK);
}

TEST(CommandParserTest, ParseSimv_TopKWithinMaxAccepted) {
  auto result = ParseCommand("SIMV 100 0.1 0.2", /*max_top_k=*/100);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->top_k, 100);
}

TEST(CommandParserTest, ParseSim_MissingArgs) {
  auto result = ParseCommand("SIM item123");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseSim_InvalidMode) {
  auto result = ParseCommand("SIM item123 10 mode=unknown");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidArgument);
}

TEST(CommandParserTest, ParseSim_UnsupportedCandidateLimit) {
  auto result = ParseCommand("SIM item123 10 candidate_limit=-1");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

// SIMV command tests
TEST(CommandParserTest, ParseSimv_Valid) {
  auto result = ParseCommand("SIMV 5 0.5 0.6 0.7");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kSimv);
  EXPECT_EQ(result->dimension, 3);
  EXPECT_EQ(result->top_k, 5);
  ASSERT_EQ(result->vector.size(), 3);
  EXPECT_FLOAT_EQ(result->vector[0], 0.5f);
  EXPECT_FLOAT_EQ(result->vector[1], 0.6f);
  EXPECT_FLOAT_EQ(result->vector[2], 0.7f);
}

TEST(CommandParserTest, ParseSimv_DimensionMismatch) {
  // Dimension is now auto-detected, test with missing floats instead
  auto result = ParseCommand("SIMV 5");  // Missing floats
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseSimv_MissingVectorAfterSupportedOptions) {
  auto result = ParseCommand("SIMV 5 min_score=0.1");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseSimv_UnsupportedExplain) {
  auto result = ParseCommand("SIMV 5 explain=on");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseSimv_UnsupportedCandidateLimit) {
  auto result = ParseCommand("SIMV 5 candidate_limit=100 0.1 0.2");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

// INFO command tests
TEST(CommandParserTest, ParseInfo) {
  auto result = ParseCommand("INFO");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kInfo);
}

// CONFIG command tests
TEST(CommandParserTest, ParseConfigHelp) {
  auto result = ParseCommand("CONFIG HELP");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kConfigHelp);
}

TEST(CommandParserTest, ParseConfigShow_WithPath) {
  auto result = ParseCommand("CONFIG SHOW events.ctx_buffer_size");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kConfigShow);
  EXPECT_EQ(result->path, "events.ctx_buffer_size");
}

TEST(CommandParserTest, ParseConfigVerify) {
  auto result = ParseCommand("CONFIG VERIFY");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kConfigVerify);
}

// DUMP command tests
TEST(CommandParserTest, ParseDumpSave) {
  auto result = ParseCommand("DUMP SAVE /data/nvecd.dmp");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kDumpSave);
  EXPECT_EQ(result->path, "/data/nvecd.dmp");
}

TEST(CommandParserTest, ParseDumpLoad) {
  auto result = ParseCommand("DUMP LOAD");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kDumpLoad);
  EXPECT_TRUE(result->path.empty());
}

// DEBUG command tests
TEST(CommandParserTest, ParseDebugOn) {
  auto result = ParseCommand("DEBUG ON");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kDebugOn);
}

TEST(CommandParserTest, ParseDebugOff) {
  auto result = ParseCommand("DEBUG OFF");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kDebugOff);
}

TEST(CommandParserTest, ParseDebug_InvalidArg) {
  auto result = ParseCommand("DEBUG INVALID");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

// CACHE command tests
TEST(CommandParserTest, ParseCacheStats) {
  auto result = ParseCommand("CACHE STATS");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kCacheStats);
}

TEST(CommandParserTest, ParseCacheClear) {
  auto result = ParseCommand("CACHE CLEAR");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kCacheClear);
}

TEST(CommandParserTest, ParseCacheEnable) {
  auto result = ParseCommand("CACHE ENABLE");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kCacheEnable);
}

TEST(CommandParserTest, ParseCacheDisable) {
  auto result = ParseCommand("CACHE DISABLE");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kCacheDisable);
}

TEST(CommandParserTest, ParseCache_MissingSubcommand) {
  auto result = ParseCommand("CACHE");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseCache_InvalidSubcommand) {
  auto result = ParseCommand("CACHE INVALID");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

TEST(CommandParserTest, ParseCache_CaseInsensitive) {
  auto result = ParseCommand("cache stats");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kCacheStats);
}

// Unknown command tests
TEST(CommandParserTest, ParseUnknown) {
  auto result = ParseCommand("FOOBAR arg1 arg2");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandUnknown);
}

// Empty command tests
TEST(CommandParserTest, ParseEmpty) {
  auto result = ParseCommand("");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
}

// ============================================================================
// EVENT timestamp parameter tests
// ============================================================================

TEST(CommandParserTest, EventAddWithTimestamp) {
  auto result = ParseCommand("EVENT ctx1 ADD item1 10 timestamp=1711411200");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kEvent);
  EXPECT_EQ(result->ctx, "ctx1");
  EXPECT_EQ(result->id, "item1");
  EXPECT_EQ(result->score, 10);
  ASSERT_TRUE(result->timestamp.has_value());
  EXPECT_EQ(*result->timestamp, 1711411200u);
}

TEST(CommandParserTest, EventSetWithTimestamp) {
  auto result = ParseCommand("EVENT ctx1 SET item1 10 timestamp=1234567890");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kEvent);
  ASSERT_TRUE(result->timestamp.has_value());
  EXPECT_EQ(*result->timestamp, 1234567890u);
}

TEST(CommandParserTest, EventDelWithTimestamp) {
  auto result = ParseCommand("EVENT ctx1 DEL item1 timestamp=9999");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kEvent);
  ASSERT_TRUE(result->timestamp.has_value());
  EXPECT_EQ(*result->timestamp, 9999u);
}

TEST(CommandParserTest, EventWithoutTimestamp) {
  auto result = ParseCommand("EVENT ctx1 ADD item1 10");
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(result->timestamp.has_value());
}

TEST(CommandParserTest, EventInvalidTimestamp) {
  auto result = ParseCommand("EVENT ctx1 ADD item1 10 timestamp=abc");
  EXPECT_FALSE(result.has_value());
}

// ============================================================================
// SIM adaptive parameter tests
// ============================================================================

TEST(CommandParserTest, SimWithAdaptiveOn) {
  auto result = ParseCommand("SIM item1 10 adaptive=on");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kSim);
  ASSERT_TRUE(result->adaptive.has_value());
  EXPECT_TRUE(*result->adaptive);
}

TEST(CommandParserTest, SimWithAdaptiveOff) {
  auto result = ParseCommand("SIM item1 10 adaptive=off");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->adaptive.has_value());
  EXPECT_FALSE(*result->adaptive);
}

TEST(CommandParserTest, SimWithUsingAndAdaptive) {
  auto result = ParseCommand("SIM item1 10 mode=fusion adaptive=on");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->mode, "fusion");
  ASSERT_TRUE(result->adaptive.has_value());
  EXPECT_TRUE(*result->adaptive);
}

TEST(CommandParserTest, SimWithAdaptiveInvalid) {
  auto result = ParseCommand("SIM item1 10 adaptive=maybe");
  EXPECT_FALSE(result.has_value());
}

// Case insensitivity tests
TEST(CommandParserTest, ParseCaseInsensitive) {
  auto result = ParseCommand("info");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kInfo);

  result = ParseCommand("Event user123 add item456 10");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->type, CommandType::kEvent);
  EXPECT_EQ(result->event_type, nvecd::events::EventType::ADD);
}

// ============================================================================
// Shared numeric validators
// ============================================================================

TEST(CommandParserTest, TimestampAcceptsOnlyUnsignedDigits) {
  for (const char* value : {"-1", "+5", "1e3", "\t5", "18446744073709551616", ""}) {
    auto result = ParseCommand(std::string("EVENT ctx1 ADD item1 10 timestamp=") + value);
    ASSERT_FALSE(result.has_value()) << value;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidArgument) << value;
  }
  auto del = ParseCommand("EVENT ctx1 DEL item1 timestamp=-1");
  ASSERT_FALSE(del.has_value());

  auto max = ParseCommand("EVENT ctx1 ADD item1 10 timestamp=18446744073709551615");
  ASSERT_TRUE(max.has_value()) << max.error().message();
  EXPECT_EQ(*max->timestamp, 18446744073709551615ULL);
}

TEST(CommandParserTest, TopKOverflowIsReportedAsTopKRangeError) {
  for (const char* request : {"SIM item1 4294967297", "SIM item1 99999999999999999999999", "SIMV 4294967297 0.1"}) {
    auto result = ParseCommand(request, 100);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidTopK) << request;
  }
  auto unbounded = ParseCommand("SIM item1 2147483648", 0);
  ASSERT_FALSE(unbounded.has_value());
  EXPECT_EQ(unbounded.error().code(), ErrorCode::kCommandInvalidTopK);

  auto negative = ParseCommand("SIM item1 -99999999999999999999999", 100);
  ASSERT_FALSE(negative.has_value());
  EXPECT_EQ(negative.error().code(), ErrorCode::kCommandInvalidTopK);
}

TEST(CommandParserTest, DenormalAndUnderflowFloatsNarrowInsteadOfFailing) {
  auto vecset = ParseCommand("VECSET item1 1e-40 1e-50 0.5");
  ASSERT_TRUE(vecset.has_value()) << vecset.error().message();
  ASSERT_EQ(vecset->vector.size(), 3u);
  EXPECT_GT(vecset->vector[0], 0.0F);
  EXPECT_EQ(vecset->vector[1], 0.0F);

  auto simv = ParseCommand("SIMV 5 min_score=1e-45 1e-40 0.5");
  ASSERT_TRUE(simv.has_value()) << simv.error().message();
  EXPECT_EQ(simv->vector.size(), 2u);
}

TEST(CommandParserTest, FloatTokensRejectNonDecimalSpellings) {
  auto overflow = ParseCommand("VECSET item1 1e39 0.5");
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(overflow.error().message(), "Invalid float: 1e39");

  auto nan = ParseCommand("VECSET item1 nan 0.5");
  ASSERT_FALSE(nan.has_value());
  EXPECT_EQ(nan.error().message(), "Invalid float: nan");

  auto hex = ParseCommand("VECSET item1 0x10 0.5");
  ASSERT_FALSE(hex.has_value());
  EXPECT_EQ(hex.error().message(), "Invalid float: 0x10");

  auto word = ParseCommand("VECSET item1 abc 0.5");
  ASSERT_FALSE(word.has_value());
  EXPECT_EQ(word.error().message(), "Failed to parse float: abc");
}

TEST(CommandParserTest, FilterIsParsedWithTheCommand) {
  auto sim = ParseCommand("SIM item1 5 filter=price>10,status:active");
  ASSERT_TRUE(sim.has_value()) << sim.error().message();
  EXPECT_EQ(sim->filter_expr, "price>10,status:active");
  EXPECT_EQ(sim->filter.conditions.size(), 2u);

  auto bad = ParseCommand("SIMV 5 filter=novalue 0.1");
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().code(), ErrorCode::kCommandParseError);
}

// ============================================================================
// AUTH separator handling
// ============================================================================

TEST(CommandParserTest, AuthPasswordIsEverythingAfterTheSeparator) {
  struct Case {
    const char* request;
    const char* password;
  };
  for (const Case& c : {Case{"AUTH secret", "secret"}, Case{"AUTH\tsecret", "secret"}, Case{" AUTH s3cret", "s3cret"},
                        Case{"\tauth pass word ", "pass word "}, Case{"AUTH  lead", " lead"}}) {
    auto result = ParseCommand(c.request);
    ASSERT_TRUE(result.has_value()) << c.request;
    EXPECT_EQ(result->type, CommandType::kAuth) << c.request;
    EXPECT_EQ(result->variable_value, c.password) << c.request;
  }
  for (const char* request : {"AUTH", "AUTH ", "AUTH\t"}) {
    auto result = ParseCommand(request);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError) << request;
  }
}

TEST(CommandParserTest, AdminCommandsRejectExtraAndMissingTokens) {
  for (const char* request :
       {"INFO now", "DUMP INFO my snap.nvec", "DUMP STATUS now", "DUMP SAVE a b", "CONFIG SHOW a b", "CACHE STATS now",
        "GET a b", "SHOW VARIABLES cache.%", "SHOW VARIABLES LIKE", "SHOW VARIABLES LIKE a b"}) {
    auto result = ParseCommand(request);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError) << request;
  }
  for (const char* request : {"INFO", "DUMP INFO snap.nvec", "DUMP STATUS", "DUMP SAVE", "CONFIG SHOW", "CACHE STATS",
                              "GET a", "SHOW VARIABLES", "SHOW VARIABLES LIKE cache.%"}) {
    EXPECT_TRUE(ParseCommand(request).has_value()) << request;
  }
  EXPECT_EQ(ParseCommand("SHOW VARIABLES like cache.%")->pattern, "cache.%");
}

TEST(CommandParserTest, LookupIdsFollowTheStoredIdentifierRule) {
  for (const char* request : {"SIM a\x01 5", "METASET a\x7F k:v", "VECDEL a\x02", "ITEMDEL a\x03"}) {
    auto result = ParseCommand(request);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandInvalidArgument) << request;
    EXPECT_EQ(result.error().message(), "ID must not contain whitespace or control characters");
  }
}

TEST(CommandParserTest, ClassifyRequestNamesTheVerbsCommandFamily) {
  EXPECT_EQ(ClassifyRequest("SIM only_id\r\n"), CommandType::kSim);
  EXPECT_EQ(ClassifyRequest("  simv 3 x"), CommandType::kSimv);
  EXPECT_EQ(ClassifyRequest("CONFIG BOGUS"), CommandType::kConfigShow);
  EXPECT_EQ(ClassifyRequest("VECSET"), CommandType::kVecset);
  EXPECT_EQ(ClassifyRequest("NOPE 1"), CommandType::kUnknown);
  EXPECT_EQ(ClassifyRequest(""), CommandType::kUnknown);
}

TEST(CommandParserTest, UnsupportedSearchOptionsKeepTheirMessages) {
  EXPECT_EQ(ParseCommand("SIM a 5 candidate_limit=10").error().message(), "candidate_limit option is not supported");
  EXPECT_EQ(ParseCommand("SIMV 5 explain=on 1 0").error().message(), "explain option is not supported");
  EXPECT_EQ(ParseCommand("SIM a 5 bogus=1").error().message(), "Invalid SIM option: bogus=1");
  EXPECT_EQ(ParseCommand("SIMV 5 mode=events 1 0").error().message(), "Invalid SIMV option: mode=events");
}

// REC / TOP and the shared search options
TEST(CommandParserTest, ParseRecWithEveryOption) {
  auto result = ParseCommand(
      "REC user1 7 mode=events adaptive=off filter=category=books min_score=0.25 max_seeds=12 exclude_seen=off "
      "exclude=a|b|a diversify=brand:2 explain=on");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kRec);
  EXPECT_EQ(result->ctx, "user1");
  EXPECT_EQ(result->top_k, 7);
  EXPECT_EQ(result->mode, "events");
  ASSERT_TRUE(result->adaptive.has_value());
  EXPECT_FALSE(*result->adaptive);
  EXPECT_EQ(result->filter_expr, "category=books");
  EXPECT_EQ(result->filter.conditions.size(), 1U);
  ASSERT_TRUE(result->min_score.has_value());
  EXPECT_FLOAT_EQ(*result->min_score, 0.25F);
  ASSERT_TRUE(result->seeds.has_value());
  EXPECT_EQ(*result->seeds, 12);
  EXPECT_FALSE(result->exclude_seen);
  EXPECT_EQ(result->exclude_ids, (std::vector<std::string>{"a", "b"}));
  ASSERT_TRUE(result->diversify.has_value());
  EXPECT_EQ(result->diversify->field, "brand");
  EXPECT_EQ(result->diversify->limit, 2);
  EXPECT_TRUE(result->explain);

  auto bare = ParseCommand("REC user1 3");
  ASSERT_TRUE(bare.has_value());
  EXPECT_EQ(bare->type, CommandType::kRec);
  EXPECT_FALSE(bare->seeds.has_value());
  EXPECT_TRUE(bare->exclude_seen);
  EXPECT_TRUE(bare->exclude_ids.empty());
  EXPECT_FALSE(bare->diversify.has_value());
  EXPECT_FALSE(bare->explain);
  EXPECT_EQ(ClassifyRequest("rec user1"), CommandType::kRec);
}

TEST(CommandParserTest, ParseTopWithEveryOption) {
  auto result = ParseCommand("TOP 5 filter=category=books exclude=x|y diversify=brand:3");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kTop);
  EXPECT_EQ(result->top_k, 5);
  EXPECT_EQ(result->filter_expr, "category=books");
  EXPECT_EQ(result->filter.conditions.size(), 1U);
  EXPECT_EQ(result->exclude_ids, (std::vector<std::string>{"x", "y"}));
  ASSERT_TRUE(result->diversify.has_value());
  EXPECT_EQ(result->diversify->limit, 3);

  auto bare = ParseCommand("TOP 10");
  ASSERT_TRUE(bare.has_value());
  EXPECT_EQ(bare->top_k, 10);
  EXPECT_EQ(ClassifyRequest("TOP"), CommandType::kTop);
}

TEST(CommandParserTest, ParseRecRejectsWrongArity) {
  for (const char* request : {"REC", "REC user1"}) {
    auto result = ParseCommand(request);
    ASSERT_FALSE(result.has_value()) << request;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
    EXPECT_EQ(result.error().message(), "REC requires at least 2 arguments: <ctx> <top_k>");
  }
  EXPECT_EQ(ParseCommand("REC user1 0").error().code(), ErrorCode::kCommandInvalidTopK);
  EXPECT_EQ(ParseCommand("REC user1 abc").error().code(), ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(ParseCommand("REC user1 11", 10).error().code(), ErrorCode::kCommandInvalidTopK);
  EXPECT_EQ(ParseCommand("REC user1 5 stray").error().message(), "Invalid REC option: stray");
}

TEST(CommandParserTest, ParseTopRejectsWrongArity) {
  auto result = ParseCommand("TOP");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
  EXPECT_EQ(result.error().message(), "TOP requires at least 1 argument: <top_k>");
  EXPECT_EQ(ParseCommand("TOP 0").error().code(), ErrorCode::kCommandInvalidTopK);
  EXPECT_EQ(ParseCommand("TOP 11", 10).error().code(), ErrorCode::kCommandInvalidTopK);
  EXPECT_EQ(ParseCommand("TOP 5 stray").error().message(), "Invalid TOP option: stray");
}

TEST(CommandParserTest, TopRefusesMinScoreUsingAdaptiveAndExplain) {
  for (const char* option : {"min_score=0.5", "mode=events", "adaptive=on"}) {
    auto result = ParseCommand(std::string("TOP 5 ") + option);
    ASSERT_FALSE(result.has_value()) << option;
    EXPECT_EQ(result.error().code(), ErrorCode::kCommandSyntaxError);
    EXPECT_EQ(result.error().message(), std::string("Invalid TOP option: ") + option);
  }
  auto explain = ParseCommand("TOP 5 explain=on");
  ASSERT_FALSE(explain.has_value());
  EXPECT_EQ(explain.error().code(), ErrorCode::kCommandSyntaxError);
  EXPECT_EQ(explain.error().message(), "explain option is not supported");
}

TEST(CommandParserTest, RankingOptionsBelongToSimAndRec) {
  for (const char* request : {"SIM item1 5 events_norm=popularity fusion_method=rrf",
                              "REC user1 5 events_norm=popularity fusion_method=rrf"}) {
    auto result = ParseCommand(request);
    ASSERT_TRUE(result.has_value()) << request << ": " << result.error().message();
    EXPECT_EQ(result->events_norm, "popularity") << request;
    EXPECT_EQ(result->fusion, "rrf") << request;
  }
  for (const char* option : {"events_norm=popularity", "fusion_method=rrf"}) {
    auto simv = ParseCommand(std::string("SIMV 5 ") + option + " 1 0 0");
    ASSERT_FALSE(simv.has_value()) << option;
    EXPECT_EQ(simv.error().code(), ErrorCode::kCommandSyntaxError);
    EXPECT_EQ(simv.error().message(), std::string("Invalid SIMV option: ") + option);
    auto top = ParseCommand(std::string("TOP 5 ") + option);
    ASSERT_FALSE(top.has_value()) << option;
    EXPECT_EQ(top.error().message(), std::string("Invalid TOP option: ") + option);
  }

  // Defaults hold without the options, and the last repeated value wins.
  auto bare = ParseCommand("SIM item1 5");
  ASSERT_TRUE(bare.has_value());
  EXPECT_EQ(bare->events_norm, "none");
  EXPECT_EQ(bare->fusion, "linear");
  auto repeated =
      ParseCommand("SIM item1 5 fusion_method=rrf fusion_method=linear events_norm=popularity events_norm=none");
  ASSERT_TRUE(repeated.has_value());
  EXPECT_EQ(repeated->fusion, "linear");
  EXPECT_EQ(repeated->events_norm, "none");

  // Values are exact lowercase; the messages come from the shared validators.
  auto upper = ParseCommand("SIM item1 5 fusion_method=RRF");
  ASSERT_FALSE(upper.has_value());
  EXPECT_EQ(upper.error().code(), ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(upper.error().message(), "Invalid fusion_method value: RRF (must be linear or rrf)");
  auto empty = ParseCommand("REC user1 5 events_norm=");
  ASSERT_FALSE(empty.has_value());
  EXPECT_EQ(empty.error().message(), "Invalid events_norm value:  (must be none or popularity)");
  auto bare_name = ParseCommand("SIM item1 5 events_norm");
  ASSERT_FALSE(bare_name.has_value());
  EXPECT_EQ(bare_name.error().message(), "Invalid SIM option: events_norm");
}

TEST(CommandParserTest, ExploreBelongsToRecOnly) {
  auto rec = ParseCommand("REC user1 10 explore=0.25:3");
  ASSERT_TRUE(rec.has_value()) << rec.error().message();
  ASSERT_TRUE(rec->explore.has_value());
  EXPECT_EQ(rec->explore->ratio, 0.25);
  EXPECT_EQ(rec->explore->max_popularity, 3.0F);
  EXPECT_FALSE(ParseCommand("REC user1 10")->explore.has_value());

  for (const char* prefix : {"SIM item1 10 ", "TOP 10 "}) {
    auto refused = ParseCommand(std::string(prefix) + "explore=0.1:5");
    ASSERT_FALSE(refused.has_value()) << prefix;
    EXPECT_EQ(refused.error().code(), ErrorCode::kCommandSyntaxError);
  }
  EXPECT_EQ(ParseCommand("SIM item1 10 explore=0.1:5").error().message(), "Invalid SIM option: explore=0.1:5");
  EXPECT_EQ(ParseCommand("TOP 10 explore=0.1:5").error().message(), "Invalid TOP option: explore=0.1:5");
  EXPECT_EQ(ParseCommand("SIMV 10 explore=0.1:5 1 0 0").error().message(), "Invalid SIMV option: explore=0.1:5");

  // Range and shape errors are the validator's, checked as doubles before narrowing.
  auto out_of_range = ParseCommand("REC user1 10 explore=1.00000001:0");
  ASSERT_FALSE(out_of_range.has_value());
  EXPECT_EQ(out_of_range.error().code(), ErrorCode::kCommandInvalidArgument);
  EXPECT_EQ(out_of_range.error().message(), "explore ratio 1.00000001 is out of range (0 to 1)");
  auto shape = ParseCommand("REC user1 10 explore=0.1");
  ASSERT_FALSE(shape.has_value());
  EXPECT_EQ(shape.error().message(), "Invalid explore value: 0.1 (expected <ratio>:<max_popularity>)");
}

TEST(CommandParserTest, ParseRecWithEveryRankingOption) {
  auto result = ParseCommand(
      "REC user1 7 mode=fusion adaptive=on filter=category=books min_score=0.25 max_seeds=12 exclude_seen=off "
      "exclude=a|b diversify=brand:2 explain=on events_norm=popularity fusion_method=rrf explore=0.5:0");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->type, CommandType::kRec);
  EXPECT_EQ(result->mode, "fusion");
  EXPECT_EQ(result->filter_expr, "category=books");
  EXPECT_EQ(*result->seeds, 12);
  EXPECT_FALSE(result->exclude_seen);
  EXPECT_EQ(result->exclude_ids, (std::vector<std::string>{"a", "b"}));
  EXPECT_TRUE(result->explain);
  EXPECT_EQ(result->events_norm, "popularity");
  EXPECT_EQ(result->fusion, "rrf");
  ASSERT_TRUE(result->explore.has_value());
  EXPECT_EQ(result->explore->ratio, 0.5);
  EXPECT_EQ(result->explore->max_popularity, 0.0F);

  // 0:0 is a valid explore that reserves no slot; -0 reads as 0.
  auto zero = ParseCommand("REC user1 7 explore=-0:-0");
  ASSERT_TRUE(zero.has_value()) << zero.error().message();
  ASSERT_TRUE(zero->explore.has_value());
  EXPECT_EQ(zero->explore->ratio, 0.0);
}

TEST(CommandParserTest, SimAcceptsExcludeDiversifyExplain) {
  auto result = ParseCommand("SIM item1 10 exclude=a|b diversify=group:2 explain=on");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->exclude_ids, (std::vector<std::string>{"a", "b"}));
  ASSERT_TRUE(result->diversify.has_value());
  EXPECT_EQ(result->diversify->field, "group");
  EXPECT_EQ(result->diversify->limit, 2);
  EXPECT_TRUE(result->explain);

  auto off = ParseCommand("SIM item1 10 explain=off");
  ASSERT_TRUE(off.has_value());
  EXPECT_FALSE(off->explain);

  auto bad = ParseCommand("SIM item1 10 explain=maybe");
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().message(), "Invalid explain value: maybe (must be on or off)");
  EXPECT_EQ(ParseCommand("SIM item1 10 diversify=group:0").error().code(), ErrorCode::kCommandInvalidArgument);
}

TEST(CommandParserTest, EmptyExcludeOptionExcludesNothing) {
  for (const char* line : {"SIM item1 10 exclude=", "REC u 5 exclude=", "TOP 5 exclude="}) {
    auto result = ParseCommand(line);
    ASSERT_TRUE(result.has_value()) << line;
    EXPECT_TRUE(result->exclude_ids.empty()) << line;
  }
  auto cleared = ParseCommand("SIM item1 10 exclude=a|b exclude=");
  ASSERT_TRUE(cleared.has_value());
  EXPECT_TRUE(cleared->exclude_ids.empty());
}

TEST(CommandParserTest, SimvAcceptsExcludeAndDiversifyButRefusesExplain) {
  auto result = ParseCommand("SIMV 5 exclude=a|b diversify=group:2 0.1 0.2");
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result->exclude_ids, (std::vector<std::string>{"a", "b"}));
  ASSERT_TRUE(result->diversify.has_value());
  EXPECT_EQ(result->diversify->limit, 2);
  EXPECT_EQ(result->dimension, 2);

  auto explain = ParseCommand("SIMV 5 explain=off 0.1 0.2");
  ASSERT_FALSE(explain.has_value());
  EXPECT_EQ(explain.error().message(), "explain option is not supported");
}

TEST(CommandParserTest, SeedsAndExcludeSeenBelongToRecOnly) {
  EXPECT_EQ(ParseCommand("SIM a 5 max_seeds=3").error().message(), "Invalid SIM option: max_seeds=3");
  EXPECT_EQ(ParseCommand("SIM a 5 exclude_seen=on").error().message(), "Invalid SIM option: exclude_seen=on");
  EXPECT_EQ(ParseCommand("SIMV 5 max_seeds=3 1 0").error().message(), "Invalid SIMV option: max_seeds=3");
  EXPECT_EQ(ParseCommand("SIMV 5 exclude_seen=off 1 0").error().message(), "Invalid SIMV option: exclude_seen=off");
  EXPECT_EQ(ParseCommand("TOP 5 max_seeds=3").error().message(), "Invalid TOP option: max_seeds=3");
  EXPECT_EQ(ParseCommand("TOP 5 exclude_seen=on").error().message(), "Invalid TOP option: exclude_seen=on");

  auto bad_seeds = ParseCommand("REC u 5 max_seeds=0");
  ASSERT_FALSE(bad_seeds.has_value());
  EXPECT_EQ(bad_seeds.error().message(), "Invalid max_seeds value: 0 (must be between 1 and 10000)");
  auto bad_seen = ParseCommand("REC u 5 exclude_seen=ON");
  ASSERT_FALSE(bad_seen.has_value());
  EXPECT_EQ(bad_seen.error().message(), "Invalid exclude_seen value: ON (must be on or off)");
}

TEST(CommandParserTest, RepeatedOptionLastWins) {
  auto rec = ParseCommand(
      "REC u 5 max_seeds=3 max_seeds=9 exclude_seen=off exclude_seen=on exclude=a exclude=b|c diversify=x:1 "
      "diversify=y:4 "
      "explain=on explain=off min_score=0.1 min_score=0.7");
  ASSERT_TRUE(rec.has_value()) << rec.error().message();
  EXPECT_EQ(*rec->seeds, 9);
  EXPECT_TRUE(rec->exclude_seen);
  EXPECT_EQ(rec->exclude_ids, (std::vector<std::string>{"b", "c"}));
  EXPECT_EQ(rec->diversify->field, "y");
  EXPECT_EQ(rec->diversify->limit, 4);
  EXPECT_FALSE(rec->explain);
  ASSERT_TRUE(rec->min_score.has_value());
  EXPECT_FLOAT_EQ(*rec->min_score, 0.7F);

  auto sim = ParseCommand("SIM a 5 mode=events mode=vectors adaptive=on adaptive=off");
  ASSERT_TRUE(sim.has_value());
  EXPECT_EQ(sim->mode, "vectors");
  EXPECT_FALSE(*sim->adaptive);
}

TEST(CommandParserTest, ParseReplicationAcceptsEverySubcommand) {
  auto status = ParseCommand("REPLICATION STATUS");
  ASSERT_TRUE(status.has_value()) << status.error().message();
  EXPECT_EQ(status->type, CommandType::kReplicationStatus);

  auto follow = ParseCommand("replication follow db1.local 7000");
  ASSERT_TRUE(follow.has_value()) << follow.error().message();
  EXPECT_EQ(follow->type, CommandType::kReplicationFollow);
  EXPECT_EQ(follow->replication_host, "db1.local");
  EXPECT_EQ(follow->replication_port, "7000");
  EXPECT_FALSE(follow->replication_discard);

  auto discard = ParseCommand("REPLICATION FOLLOW db1.local 7000 discard");
  ASSERT_TRUE(discard.has_value()) << discard.error().message();
  EXPECT_TRUE(discard->replication_discard);

  auto promote = ParseCommand("REPLICATION PROMOTE");
  ASSERT_TRUE(promote.has_value()) << promote.error().message();
  EXPECT_EQ(promote->type, CommandType::kReplicationPromote);
  EXPECT_FALSE(promote->replication_force);

  auto force = ParseCommand("REPLICATION PROMOTE Force");
  ASSERT_TRUE(force.has_value()) << force.error().message();
  EXPECT_TRUE(force->replication_force);

  auto handover = ParseCommand("REPLICATION HANDOVER db2.local 7001 5000");
  ASSERT_TRUE(handover.has_value()) << handover.error().message();
  EXPECT_EQ(handover->type, CommandType::kReplicationHandover);
  EXPECT_EQ(handover->replication_host, "db2.local");
  EXPECT_EQ(handover->replication_port, "7001");
  EXPECT_EQ(handover->replication_timeout_ms, "5000");
}

TEST(CommandParserTest, ParseReplicationLeavesValueCheckingToTheHandler) {
  auto follow = ParseCommand("REPLICATION FOLLOW db1 0");
  ASSERT_TRUE(follow.has_value()) << follow.error().message();
  EXPECT_EQ(follow->replication_port, "0");

  auto handover = ParseCommand("REPLICATION HANDOVER db1 99999 abc");
  ASSERT_TRUE(handover.has_value()) << handover.error().message();
  EXPECT_EQ(handover->replication_port, "99999");
  EXPECT_EQ(handover->replication_timeout_ms, "abc");
}

TEST(CommandParserTest, ParseReplicationRejectsWrongArity) {
  struct Case {
    const char* request;
    const char* message;
  };
  const Case cases[] = {
      {"REPLICATION", "REPLICATION requires subcommand: STATUS|FOLLOW|PROMOTE|HANDOVER"},
      {"REPLICATION FOLLOW", "REPLICATION FOLLOW requires 2-3 arguments: <host> <port> [DISCARD]"},
      {"REPLICATION FOLLOW db1", "REPLICATION FOLLOW requires 2-3 arguments: <host> <port> [DISCARD]"},
      {"REPLICATION HANDOVER", "REPLICATION HANDOVER requires 3 arguments: <host> <port> <timeout_ms>"},
      {"REPLICATION HANDOVER db1 7000", "REPLICATION HANDOVER requires 3 arguments: <host> <port> <timeout_ms>"},
      {"REPLICATION RESET", "Unknown REPLICATION subcommand: RESET"},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.request);
    auto parsed = ParseCommand(test_case.request);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().message(), test_case.message);
  }
}

TEST(CommandParserTest, ParseReplicationRejectsUnknownOptions) {
  const char* const requests[] = {
      "REPLICATION STATUS now",  "REPLICATION FOLLOW db1 7000 KEEP", "REPLICATION FOLLOW db1 7000 DISCARD extra",
      "REPLICATION PROMOTE NOW", "REPLICATION PROMOTE FORCE extra",  "REPLICATION HANDOVER db1 7000 5000 extra",
  };
  for (const char* request : requests) {
    SCOPED_TRACE(request);
    auto parsed = ParseCommand(request);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().message(), "unknown option");
  }
}

TEST(CommandParserTest, ClassifyRequestNamesReplicationAsItsStatusCommand) {
  EXPECT_EQ(ClassifyRequest("REPLICATION FOLLOW db1 7000"), CommandType::kReplicationStatus);
  EXPECT_EQ(ClassifyRequest("replication"), CommandType::kReplicationStatus);
}
