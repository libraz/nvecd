/**
 * @file nvecdclient_shape_test.cpp
 * @brief Client error codes, quoting, typed replies and local refusals, each pinned to the server's own rule
 *
 * The client links only nvecd_utils, so it repeats the server's checks and
 * texts instead of calling them. These tests drive the server function and the
 * client with the same input and require the same outcome.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "canned_response_server.h"
#include "client/cache_statistics_fields.h"
#include "client/closed_set_words.h"
#include "client/debug_info_fields.h"
#include "client/dump_status_fields.h"
#include "client/metaset_wire.h"
#include "client/nvecdclient.h"
#include "client/reply_parsers.h"
#include "client/server_info_fields.h"
#include "config/config.h"
#include "events/event_store.h"
#include "server/argument_validation.h"
#include "server/command_parser.h"
#include "server/error_reply.h"
#include "server/filter_parser.h"
#include "server/handlers/debug_handler.h"
#include "server/handlers/info_fields.h"
#include "server/refusals.h"
#include "server/replication/control.h"
#include "similarity/similarity_result.h"
#include "storage/snapshot_fork.h"
#include "utils/error_class.h"
#include "utils/memory_utils.h"
#include "utils/path_utils.h"
#include "utils/quoted_value.h"

using namespace nvecd::client;
using nvecd::testing::CannedResponseServer;
namespace handlers = nvecd::server::handlers;
namespace server = nvecd::server;
namespace utils = nvecd::utils;
namespace replication = nvecd::server::replication;
namespace similarity = nvecd::similarity;
namespace storage = nvecd::storage;

namespace {

ClientConfig CannedConfig(const CannedResponseServer& server) {
  ClientConfig config;
  config.host = "127.0.0.1";
  config.port = server.Port();
  config.timeout_ms = 2000;
  return config;
}

/// The message of a refused call, or "" when the call was not refused locally.
template <typename T>
std::string LocalRefusal(const Expected<T>& result) {
  if (!result && result.error().code() == ErrorCode::kInvalidClientArgument) {
    return result.error().message();
  }
  return "";
}

/// The message of a server-side refusal, or "" when the server accepts.
template <typename T>
std::string ServerRefusal(const utils::Expected<T, utils::Error>& result) {
  return result ? std::string() : result.error().message();
}

}  // namespace

//
// Error codes
//

TEST(NvecdClientErrorCodeTest, EveryServerClassMapsToItsOwnCodeInTableOrder) {
  std::vector<std::string> replies;
  for (const auto error_class : utils::kAllErrorClasses) {
    replies.push_back(server::FormatErrorReply(error_class, "refused for a reason"));
  }
  CannedResponseServer server(replies);
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());

  std::set<ErrorCode> seen;
  const auto first = static_cast<uint32_t>(ErrorCode::kArg);
  for (size_t index = 0; index < utils::kAllErrorClasses.size(); ++index) {
    SCOPED_TRACE(utils::ErrorClassToken(utils::kAllErrorClasses[index]));
    const auto reply = client.SendCommand("PING");
    ASSERT_FALSE(reply);
    EXPECT_EQ(static_cast<uint32_t>(reply.error().code()), first + index);
    EXPECT_EQ(reply.error().message(), "refused for a reason");
    EXPECT_TRUE(reply.error().context().empty());
    seen.insert(reply.error().code());
  }
  EXPECT_EQ(seen.size(), utils::kAllErrorClasses.size());
  EXPECT_EQ(first, 7100U);
  EXPECT_EQ(static_cast<uint32_t>(ErrorCode::kInternal), first + utils::kAllErrorClasses.size() - 1);
  client.Disconnect();
}

TEST(NvecdClientErrorCodeTest, AnUnknownTokenKeepsTheWholeTextAndNamesTheToken) {
  ASSERT_FALSE(utils::ErrorClassFromToken("TEAPOT").has_value());
  CannedResponseServer server({"ERROR TEAPOT Short and stout\r\n"});
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());

  const auto reply = client.Vecdel("item");
  ASSERT_FALSE(reply);
  EXPECT_EQ(reply.error().code(), ErrorCode::kUnknownServerError);
  EXPECT_EQ(static_cast<uint32_t>(reply.error().code()), 7199U);
  EXPECT_EQ(reply.error().message(), "TEAPOT Short and stout");
  EXPECT_EQ(reply.error().context(), "TEAPOT");
  client.Disconnect();
}

TEST(NvecdClientShapeTest, RefusalsMapToTheirClientCodes) {
  struct Row {
    const char* token;
    utils::Error refusal;
    ErrorCode code;
  };
  const std::vector<Row> rows = {
      {"READONLY", server::refusal::ReplicaWrite(), ErrorCode::kReadOnly},
      {"PERSISTENCE", server::refusal::PersistenceFailed(), ErrorCode::kPersistence},
      {"NOMEMORY", server::refusal::MemoryLimit(), ErrorCode::kNoMemory},
      {"LOADING", server::refusal::Loading(), ErrorCode::kLoading},
      {"SHUTDOWN", server::refusal::ShuttingDown(), ErrorCode::kShutdown},
      {"CONFLICT", server::refusal::DumpLoadOnReplica(), ErrorCode::kConflict},
      {"NOAUTH", server::refusal::AuthRequired(), ErrorCode::kNoAuth},
      {"WRONGPASS", server::refusal::WrongPassword(), ErrorCode::kWrongPass},
      {"NOPERM", server::refusal::AccessDenied(), ErrorCode::kNoPerm},
      {"SERVER_BUSY", server::refusal::TooManyConnections(), ErrorCode::kServerBusy},
      {"RATELIMIT", server::refusal::RateLimited(), ErrorCode::kRateLimit},
      {"SNAPSHOT_BUSY", server::refusal::SnapshotBusy(), ErrorCode::kSnapshotBusy},
  };

  for (const auto& row : rows) {
    SCOPED_TRACE(row.token);
    const std::string reply = server::FormatErrorReply(row.refusal);
    ASSERT_EQ(reply.rfind(std::string("ERROR ") + row.token + " ", 0), 0U) << reply;

    CannedResponseServer server({reply});
    ASSERT_GT(server.Port(), 0);
    NvecdClient client(CannedConfig(server));
    ASSERT_TRUE(client.Connect());
    const auto written = client.Vecdel("item");
    ASSERT_FALSE(written);
    EXPECT_EQ(written.error().code(), row.code);
    EXPECT_EQ(written.error().message(), row.refusal.message());
    client.Disconnect();
  }
}

//
// Local refusals
//

TEST(NvecdClientShapeTest, NoEffectTextsMatchTheServer) {
  const std::vector<std::pair<SearchMode, std::string_view>> modes = {
      {SearchMode::kEvents, similarity::kSearchModeEvents},
      {SearchMode::kVectors, similarity::kSearchModeVectors},
      {SearchMode::kFusion, similarity::kSearchModeFusion},
  };
  NvecdClient client(ClientConfig{});

  for (const auto& [mode, word] : modes) {
    for (int given = 0; given < 8; ++given) {
      const bool adaptive = (given & 1) != 0;
      const bool events_norm = (given & 2) != 0;
      const bool fusion_method = (given & 4) != 0;
      SCOPED_TRACE(::testing::Message() << "mode=" << word << " adaptive=" << adaptive << " events_norm=" << events_norm
                                        << " fusion_method=" << fusion_method);
      RecOptions options;
      if (adaptive) {
        options.adaptive = true;
      }
      if (events_norm) {
        options.events_norm = EventsNorm::kNone;
      }
      if (fusion_method) {
        options.fusion_method = FusionMethod::kLinear;
      }

      const std::string expected = ServerRefusal(
          server::ValidateOptionEffect(word, adaptive, events_norm, fusion_method, server::OptionSurface::kTcp));
      const auto sim = client.Sim("item", 1, mode, options);
      const auto rec = client.Rec("ctx", 1, mode, options);
      ASSERT_FALSE(sim);
      ASSERT_FALSE(rec);
      EXPECT_EQ(LocalRefusal(sim), expected);
      EXPECT_EQ(LocalRefusal(rec), expected);
      if (expected.empty()) {
        EXPECT_EQ(sim.error().code(), ErrorCode::kNotConnected);
        EXPECT_EQ(rec.error().code(), ErrorCode::kNotConnected);
      }
    }
  }
}

TEST(NvecdClientShapeTest, EventArityTextsMatchTheServer) {
  NvecdClient client(ClientConfig{});
  EXPECT_EQ(LocalRefusal(client.Event("ctx", EventType::kAdd, "item")),
            ServerRefusal(server::ParseCommand("EVENT ctx ADD item")));
  EXPECT_EQ(LocalRefusal(client.Event("ctx", EventType::kSet, "item")),
            ServerRefusal(server::ParseCommand("EVENT ctx SET item")));
  // The server answers a DEL with too many arguments with this text; a score is one argument too many.
  EXPECT_EQ(LocalRefusal(client.Event("ctx", EventType::kDel, "item", 5)),
            ServerRefusal(server::ParseCommand("EVENT ctx DEL item 5 6")));

  // The matching overload is not refused locally.
  EXPECT_EQ(client.Event("ctx", EventType::kAdd, "item", 5).error().code(), ErrorCode::kNotConnected);
  EXPECT_EQ(client.Event("ctx", EventType::kDel, "item").error().code(), ErrorCode::kNotConnected);
}

TEST(NvecdClientShapeTest, EventTypeWordsAreTheServers) {
  const std::array<std::pair<EventType, nvecd::events::EventType>, 3> types = {{
      {EventType::kAdd, nvecd::events::EventType::ADD},
      {EventType::kSet, nvecd::events::EventType::SET},
      {EventType::kDel, nvecd::events::EventType::DEL},
  }};
  for (const auto& [client_type, server_type] : types) {
    const std::string word(nvecd::events::EventTypeWord(server_type));
    SCOPED_TRACE(word);
    CannedResponseServer server({"OK EVENT\r\n"});
    ASSERT_GT(server.Port(), 0);
    NvecdClient client(CannedConfig(server));
    ASSERT_TRUE(client.Connect());
    const auto sent =
        client_type == EventType::kDel ? client.Event("c", client_type, "i") : client.Event("c", client_type, "i", 1);
    ASSERT_TRUE(sent) << sent.error().message();
    ASSERT_EQ(server.Commands().size(), 1U);
    EXPECT_EQ(server.Commands()[0].rfind("EVENT c " + word + " i", 0), 0U) << server.Commands()[0];
  }
}

TEST(NvecdClientShapeTest, LocalRefusalTextsMatchTheServer) {
  NvecdClient client(ClientConfig{});
  const auto expect_same = [](const std::string& client_text, const std::string& server_text) {
    EXPECT_FALSE(server_text.empty());
    EXPECT_EQ(client_text, server_text);
  };

  expect_same(LocalRefusal(client.Event("ctx", EventType::kAdd, "item", 150)),
              ServerRefusal(server::ParseCommand("EVENT ctx ADD item 150")));
  expect_same(LocalRefusal(client.Vecset("item", {})), ServerRefusal(server::ParseCommand("VECSET item")));
  expect_same(LocalRefusal(client.Simv({}, 5)), ServerRefusal(server::ParseCommand("SIMV 5")));
  expect_same(LocalRefusal(client.Load("")), ServerRefusal(server::ParseCommand("DUMP LOAD")));
  expect_same(LocalRefusal(client.DumpVerify("")), ServerRefusal(server::ParseCommand("DUMP VERIFY")));
  expect_same(LocalRefusal(client.DumpInfo("")), ServerRefusal(server::ParseCommand("DUMP INFO")));
  expect_same(LocalRefusal(client.Save("snap\tshot.dmp")),
              ServerRefusal(utils::ValidateDumpPath("snap\tshot.dmp", "/tmp")));

  expect_same(LocalRefusal(detail::FormatMetasetCommand("item", {{"two words", "1", false}})),
              ServerRefusal(server::ValidateMetadata(nvecd::vectors::Metadata{{"two words", int64_t{1}}})));
  expect_same(LocalRefusal(detail::FormatMetasetCommand("item", {{"k", "1", false}, {"k", "2", false}})),
              ServerRefusal(server::ParseCommand("METASET item k:1,k:2")));
}

TEST(NvecdClientShapeTest, DiversifyFieldRuleMatchesTheServer) {
  NvecdClient client(ClientConfig{});
  for (const std::string field : {"topic", "", "a:b", "a=b", "a,b", "a<b", "a>b", "a!b"}) {
    SCOPED_TRACE(field);
    FilterOptions options;
    options.diversify = Diversify{field, 2};
    const auto top = client.Top(5, options);
    ASSERT_FALSE(top);
    EXPECT_EQ(LocalRefusal(top), ServerRefusal(server::ValidateDiversify(field, 2, 0)));
  }

  // A TCP token cannot hold whitespace, so the client refuses it with the same text shape.
  FilterOptions spaced;
  spaced.diversify = Diversify{"two words", 2};
  EXPECT_EQ(LocalRefusal(client.Top(5, spaced)), "Invalid diversify value: two words:2 (expected <field>:<n>)");
}

//
// Quoting
//

namespace {

enum class ValueKind { kMetasetString, kMetasetBare, kExcludeElement };

struct QuotingRow {
  ValueKind kind;
  const char* special;
  const char* position;
};

// Pairwise over value kind, special byte and its position.
const std::vector<QuotingRow>& QuotingRows() {
  static const std::vector<QuotingRow> rows = {
      {ValueKind::kMetasetString, "double_quote", "start"},
      {ValueKind::kMetasetString, "comma", "middle"},
      {ValueKind::kExcludeElement, "comma", "start"},
      {ValueKind::kMetasetString, "colon", "end"},
      {ValueKind::kExcludeElement, "none", "whole"},
      {ValueKind::kMetasetBare, "pipe", "end"},
      {ValueKind::kExcludeElement, "double_quote", "end"},
      {ValueKind::kMetasetString, "empty", "whole"},
      {ValueKind::kMetasetBare, "comma", "end"},
      {ValueKind::kExcludeElement, "colon", "middle"},
      {ValueKind::kMetasetString, "none", "whole"},
      {ValueKind::kExcludeElement, "backslash", "end"},
      {ValueKind::kMetasetBare, "empty", "whole"},
      {ValueKind::kMetasetString, "space", "end"},
      {ValueKind::kMetasetBare, "none", "whole"},
      {ValueKind::kMetasetBare, "comma", "middle"},
      {ValueKind::kMetasetBare, "backslash", "start"},
      {ValueKind::kMetasetString, "pipe", "middle"},
      {ValueKind::kMetasetBare, "double_quote", "middle"},
      {ValueKind::kExcludeElement, "space", "start"},
      {ValueKind::kMetasetBare, "colon", "start"},
      {ValueKind::kMetasetString, "backslash", "middle"},
      {ValueKind::kExcludeElement, "pipe", "start"},
      {ValueKind::kMetasetBare, "space", "middle"},
      {ValueKind::kExcludeElement, "empty", "whole"},
  };
  return rows;
}

/// The value a row describes: its special byte placed at its position.
std::string RowValue(const QuotingRow& row) {
  const std::string special = row.special;
  if (special == "none") {
    return "plain";
  }
  if (special == "empty") {
    return "";
  }
  const std::map<std::string, char> bytes = {{"double_quote", '"'}, {"comma", ','},      {"colon", ':'},
                                             {"pipe", '|'},         {"backslash", '\\'}, {"space", ' '}};
  const char byte = bytes.at(special);
  const std::string position = row.position;
  if (position == "start") {
    return byte + std::string("v");
  }
  if (position == "middle") {
    return "a" + std::string(1, byte) + "b";
  }
  return "v" + std::string(1, byte);
}

std::vector<QuotingRow> RowsOf(ValueKind kind) {
  std::vector<QuotingRow> selected;
  for (const auto& row : QuotingRows()) {
    if (row.kind == kind) {
      selected.push_back(row);
    }
  }
  return selected;
}

}  // namespace

TEST(NvecdClientShapeTest, QuotingMetasetStringsAlwaysQuotedAndReadBackByTheServer) {
  for (const auto& row : RowsOf(ValueKind::kMetasetString)) {
    const std::string value = RowValue(row);
    SCOPED_TRACE(::testing::Message() << row.special << " " << row.position << " [" << value << "]");
    const auto command = detail::FormatMetasetCommand("item", {{"k", value, true}});
    ASSERT_TRUE(command) << command.error().message();
    EXPECT_EQ(*command, "METASET item k:" + utils::QuoteValue(value));

    const auto parsed = server::ParseCommand(*command);
    ASSERT_TRUE(parsed) << parsed.error().message();
    ASSERT_TRUE(parsed->metadata.has_value());
    const auto& stored = parsed->metadata->at("k");
    ASSERT_TRUE(std::holds_alternative<std::string>(stored));
    EXPECT_EQ(std::get<std::string>(stored), value);
  }
}

TEST(NvecdClientShapeTest, QuotingMetasetBareValuesGoAsWrittenOrAreRefused) {
  for (const auto& row : RowsOf(ValueKind::kMetasetBare)) {
    const std::string value = RowValue(row);
    SCOPED_TRACE(::testing::Message() << row.special << " " << row.position << " [" << value << "]");
    const auto command = detail::FormatMetasetCommand("item", {{"k", value, false}});
    const bool refused = value.empty() || value.find_first_of(" \"") != std::string::npos;
    if (refused) {
      ASSERT_FALSE(command);
      EXPECT_EQ(command.error().code(), ErrorCode::kInvalidClientArgument);
      EXPECT_EQ(command.error().message(), "Bare metadata value for k is empty or contains a space or a double quote");
    } else {
      ASSERT_TRUE(command) << command.error().message();
      EXPECT_EQ(*command, "METASET item k:" + value);
    }
  }
}

TEST(NvecdClientShapeTest, QuotingExcludeElementsMatchTheServer) {
  for (const auto& row : RowsOf(ValueKind::kExcludeElement)) {
    const std::string value = RowValue(row);
    SCOPED_TRACE(::testing::Message() << row.special << " " << row.position << " [" << value << "]");
    const std::string server_refusal = ServerRefusal(server::ValidateExcludeIds({value}));

    CannedResponseServer server({"OK RESULTS 0\r\nEND\r\n"});
    ASSERT_GT(server.Port(), 0);
    NvecdClient client(CannedConfig(server));
    ASSERT_TRUE(client.Connect());
    SimOptions options;
    options.exclude = {value};
    const auto result = client.Sim("item", 4, SearchMode::kFusion, options);
    EXPECT_EQ(LocalRefusal(result), server_refusal);
    if (!server_refusal.empty()) {
      EXPECT_TRUE(server.Commands().empty());
      client.Disconnect();
      continue;
    }
    ASSERT_TRUE(result) << result.error().message();
    const std::string element = utils::NeedsQuoting(value) ? utils::QuoteValue(value) : value;
    const std::string wire = "SIM item 4 mode=fusion exclude=" + element;
    EXPECT_EQ(server.Commands(), (std::vector<std::string>{wire + "\r\n"}));
    client.Disconnect();

    const auto parsed = server::ParseCommand(wire);
    ASSERT_TRUE(parsed) << parsed.error().message();
    EXPECT_EQ(parsed->exclude_ids, (std::vector<std::string>{value}));
  }
}

TEST(NvecdClientShapeTest, MetadataValueFromAStringLiteralHoldsTheString) {
  const MetadataValue value("007");
  ASSERT_TRUE(std::holds_alternative<std::string>(value.value()));
  EXPECT_EQ(std::get<std::string>(value.value()), "007");

  // Every literal kind lands on the alternative its type names, whatever the standard library's variant rules.
  EXPECT_EQ(MetadataValue(std::string_view("sv")).value(), MetadataValue::Variant(std::string("sv")));
  EXPECT_EQ(MetadataValue(7).value(), MetadataValue::Variant(int64_t{7}));
  EXPECT_EQ(MetadataValue(-7L).value(), MetadataValue::Variant(int64_t{-7}));
  EXPECT_EQ(MetadataValue(7U).value(), MetadataValue::Variant(int64_t{7}));
  EXPECT_EQ(MetadataValue(2.5F).value(), MetadataValue::Variant(2.5));
  EXPECT_EQ(MetadataValue(2.5).value(), MetadataValue::Variant(2.5));
  EXPECT_EQ(MetadataValue(true).value(), MetadataValue::Variant(true));
  EXPECT_EQ(MetadataValue().value(), MetadataValue::Variant(std::string()));
  static_assert(!std::is_constructible_v<MetadataValue, uint64_t>, "a 64-bit unsigned value may not fit int64_t");

  CannedResponseServer server({"OK METASET\r\n"});
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.Metaset("item", Metadata{{"code", "007"}, {"count", 7}, {"ratio", 2.0}, {"on", true}}));
  const std::string wire = "METASET item code:\"007\",count:7,on:true,ratio:2.0";
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{wire + "\r\n"}));
  client.Disconnect();

  // The server types each value as the caller did.
  const auto parsed = server::ParseCommand(wire);
  ASSERT_TRUE(parsed) << parsed.error().message();
  ASSERT_TRUE(parsed->metadata.has_value());
  EXPECT_EQ(parsed->metadata->at("code"), nvecd::vectors::MetadataValue(std::string("007")));
  EXPECT_EQ(parsed->metadata->at("count"), nvecd::vectors::MetadataValue(int64_t{7}));
  EXPECT_EQ(parsed->metadata->at("ratio"), nvecd::vectors::MetadataValue(2.0));
  EXPECT_EQ(parsed->metadata->at("on"), nvecd::vectors::MetadataValue(true));
}

TEST(NvecdClientShapeTest, EmptyMetadataClearsAndANonFiniteNumberIsRefused) {
  CannedResponseServer server({"OK METASET\r\n"});
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.Metaset("item", Metadata{}));

  const auto refused = client.Metaset("item", Metadata{{"ratio", std::numeric_limits<double>::infinity()}});
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().code(), ErrorCode::kInvalidClientArgument);
  EXPECT_EQ(server.Commands(), (std::vector<std::string>{"METASET item\r\n"}));
  client.Disconnect();
}

//
// Typed replies
//

namespace {

/// The reply's numeric value as a double; text values are not expected here.
double AsNumber(const handlers::InfoValue& value) {
  if (const auto* number = std::get_if<uint64_t>(&value)) {
    return static_cast<double>(*number);
  }
  if (const auto* flag = std::get_if<bool>(&value)) {
    return *flag ? 1.0 : 0.0;
  }
  if (const auto* real = std::get_if<double>(&value)) {
    return *real;
  }
  ADD_FAILURE() << "text value where a number was expected";
  return 0.0;
}

/**
 * @brief Distinct values for every figure the INFO and CACHE STATS rows read
 *
 * Numbers and texts are distinct and non-empty within a set. The two flags and
 * the three closed-set words differ between the sets, so a member reading the
 * wrong one of them fails one of the two.
 */
handlers::IntrospectionInputs DistinctInputs(bool second_set) {
  handlers::IntrospectionInputs in;
  in.version = "9.8.7";
  in.uptime_seconds = 11;
  in.total_commands = 12;
  in.failed_commands = 13;
  in.total_connections = 14;
  in.active_connections = 15;
  in.total_events = 16;
  in.vectors = 17;
  in.tracked_ids = 18;
  in.contexts = 19;
  in.metadata_items = 58;
  in.deleted_items = 20;
  in.deleted_item_events_dropped = 21;
  in.http_total_connections = 22;
  in.http_active_connections = 23;
  in.connections_refused_limit = 24;
  in.connections_refused_acl = 25;
  in.connections_refused_per_ip = 26;
  in.connections_closed_response_buffer_limit = 30;
  in.requests_refused_acl = 46;
  in.requests_refused_rate_limit = 47;
  in.requests_refused_buffer_limit = 48;
  in.requests_refused_busy = 49;
  in.requests_refused_auth = 50;
  in.busy_workers = 27;
  in.queued_connections = 28;
  in.http_busy_workers = 29;
  in.event_calls = 41;
  in.sim_calls = 42;
  in.vecset_calls = 43;
  in.wal_replay_records_skipped = 44;
  in.dimension = 45;

  in.cache_enabled = true;
  in.cache_compression_enabled = false;
  in.cache_entries = 31;
  in.cache_memory_bytes = 3 * nvecd::config::defaults::kBytesPerMB;
  in.cache_min_query_cost_ms = 3.75;
  in.cache_ttl_sec = 32;
  in.cache_eviction_batch_size = 33;
  in.cache_max_memory_bytes = 64 * nvecd::config::defaults::kBytesPerMB;
  in.cache_total_queries = 34;
  in.cache_hits = 35;
  in.cache_misses = 36;
  in.cache_misses_invalidated = 37;
  in.cache_misses_not_found = 38;
  in.cache_hit_rate = 0.25;
  in.cache_evictions = 39;
  in.cache_ttl_expirations = 40;
  in.cache_avg_hit_latency_ms = 1.5;
  in.cache_avg_miss_latency_ms = 2.25;
  in.cache_total_time_saved_ms = 12.5;

  // Byte figures whose *_human texts all differ: 3.00KB, 5.00KB, 7.00KB, 16.0KB, 9.00KB, 11.0KB, 4.00MB, 1.00MB.
  in.memory.vector_matrix_bytes = 51;
  in.memory.events_bytes = 3 * 1024;
  in.memory.vectors_bytes = 5 * 1024;
  in.memory.co_index_bytes = 7 * 1024;
  in.memory.metadata_bytes = 1024;
  in.memory.ann_index_bytes = 52;
  in.memory.ann_stash_bytes = 53;
  in.memory.memory_limit_bytes = 54;
  in.memory.memory_limited = !second_set;
  in.memory_health = utils::MemoryHealthStatusToString(second_set ? utils::MemoryHealthStatus::CRITICAL
                                                                  : utils::MemoryHealthStatus::WARNING);
  in.process = nvecd::utils::ProcessMemoryInfo{9 * 1024, 55, 11 * 1024};
  in.system = nvecd::utils::SystemMemoryInfo{4 * 1024 * 1024, 1024 * 1024, 56, 57};  // usage ratio 0.75

  in.maintenance.decay_runs = 61;
  in.maintenance.decay_last_duration_us = 2500;  // 2.5 ms
  in.maintenance.decay_last_time = 62;
  in.maintenance.co_pairs = 63;
  in.maintenance.sweep_passes = 64;
  in.maintenance.sweep_removed = 65;
  in.maintenance.contexts_evicted = 66;
  in.maintenance.context_states_evicted = 67;
  in.maintenance.snapshot_last_size_bytes = 68;
  in.maintenance.snapshot_last_duration_ms = 69;

  in.replication.role = second_set ? replication::kRolePrimary : replication::kRoleReplica;
  in.replication.replication_history_id = "a1b2c3";
  in.replication.wal_sequence = 71;
  in.replication.wal_durable_sequence = 72;
  in.replication.replication_source = "10.0.0.7:11018";
  in.replication.replication_link_state = "streaming";
  in.replication.replication_applied_sequence = 73;
  in.replication.replication_lag_records = 74;
  in.replication.replication_lag_ms = 75;
  in.replication.replication_replicas = 76;
  in.replication.replication_config_mismatch = second_set ? 1 : 0;
  in.replication.replication_records_skipped = 77;
  in.replication.replication_full_syncs = 78;
  in.replication.replication_connections_refused_limit = 79;
  in.replication.replication_connections_refused_acl = 80;
  in.replication.replication_handshakes_refused = 81;
  in.replication.replication_handover_state =
      second_set ? replication::kHandoverUnresolved : replication::kHandoverInProgress;
  in.replication.replication_last_handover_result = std::string(replication::kHandoverResultTimedOut);
  return in;
}

/// Every enumerator and the word the server renders for it, read from the server's own constants.
template <typename Enum>
struct EnumWord {
  Enum value;
  std::string word;
};
const std::vector<EnumWord<ReplicationRole>>& RoleWords() {
  static const std::vector<EnumWord<ReplicationRole>> words = {
      {ReplicationRole::kPrimary, replication::kRolePrimary},
      {ReplicationRole::kReplica, replication::kRoleReplica},
  };
  return words;
}
const std::vector<EnumWord<HandoverState>>& HandoverWords() {
  static const std::vector<EnumWord<HandoverState>> words = {
      {HandoverState::kNone, replication::kHandoverNone},
      {HandoverState::kInProgress, replication::kHandoverInProgress},
      {HandoverState::kUnresolved, replication::kHandoverUnresolved},
  };
  return words;
}
const std::vector<EnumWord<MemoryHealth>>& HealthWords() {
  static const std::vector<EnumWord<MemoryHealth>> words = {
      {MemoryHealth::kHealthy, utils::MemoryHealthStatusToString(utils::MemoryHealthStatus::HEALTHY)},
      {MemoryHealth::kWarning, utils::MemoryHealthStatusToString(utils::MemoryHealthStatus::WARNING)},
      {MemoryHealth::kCritical, utils::MemoryHealthStatusToString(utils::MemoryHealthStatus::CRITICAL)},
      {MemoryHealth::kUnknown, utils::MemoryHealthStatusToString(utils::MemoryHealthStatus::UNKNOWN)},
  };
  return words;
}

const std::vector<EnumWord<DumpState>>& DumpStateWords() {
  static const std::vector<EnumWord<DumpState>> words = {
      {DumpState::kIdle, std::string(storage::SnapshotStatusWord(storage::SnapshotStatus::kIdle))},
      {DumpState::kInProgress, std::string(storage::SnapshotStatusWord(storage::SnapshotStatus::kInProgress))},
      {DumpState::kCompleted, std::string(storage::SnapshotStatusWord(storage::SnapshotStatus::kCompleted))},
      {DumpState::kFailed, std::string(storage::SnapshotStatusWord(storage::SnapshotStatus::kFailed))},
  };
  return words;
}

template <typename Enum>
std::string WordOf(Enum value, const std::vector<EnumWord<Enum>>& words) {
  for (const auto& entry : words) {
    if (entry.value == value) {
      return entry.word;
    }
  }
  return "";
}

// A member's value against the row the server rendered for its key.
void ExpectHolds(uint64_t member, const handlers::InfoValue& row) {
  ASSERT_TRUE(std::holds_alternative<uint64_t>(row));
  EXPECT_EQ(member, std::get<uint64_t>(row));
}
void ExpectHolds(double member, const handlers::InfoValue& row) {
  ASSERT_TRUE(std::holds_alternative<double>(row));
  EXPECT_DOUBLE_EQ(member, std::get<double>(row));
}
void ExpectHolds(bool member, const handlers::InfoValue& row) {
  ASSERT_TRUE(std::holds_alternative<bool>(row));
  EXPECT_EQ(member, std::get<bool>(row));
}
void ExpectHolds(const std::string& member, const handlers::InfoValue& row) {
  ASSERT_TRUE(std::holds_alternative<std::string>(row));
  EXPECT_EQ(member, std::get<std::string>(row));
}
void ExpectHolds(ReplicationRole member, const handlers::InfoValue& row) {
  ExpectHolds(WordOf(member, RoleWords()), row);
}
void ExpectHolds(HandoverState member, const handlers::InfoValue& row) {
  ExpectHolds(WordOf(member, HandoverWords()), row);
}
void ExpectHolds(MemoryHealth member, const handlers::InfoValue& row) {
  ExpectHolds(WordOf(member, HealthWords()), row);
}
template <typename T>
void ExpectHolds(const std::optional<T>& member, const handlers::InfoValue& row) {
  ASSERT_TRUE(member.has_value());
  ExpectHolds(*member, row);
}

/// The INFO reply the server renders from @p inputs, every section included.
std::string RenderInfo(const handlers::IntrospectionInputs& inputs) {
  std::string reply = "OK INFO\r\n";
  for (const auto section :
       {handlers::InfoSection::kServer, handlers::InfoSection::kStats, handlers::InfoSection::kMemory,
        handlers::InfoSection::kCache, handlers::InfoSection::kData, handlers::InfoSection::kMaintenance,
        handlers::InfoSection::kReplication}) {
    reply += handlers::FormatInfoRows(section, handlers::kOnInfo, inputs);
  }
  return reply + "END\r\n";
}

handlers::InfoValue FieldValue(std::string_view key, const handlers::IntrospectionInputs& inputs) {
  const handlers::InfoField* field = handlers::FindInfoField(key);
  if (field == nullptr) {
    ADD_FAILURE() << "no INFO field named " << key;
    return handlers::InfoValue{};
  }
  auto value = field->get(inputs);
  if (!value) {
    ADD_FAILURE() << "INFO field " << key << " rendered nothing";
    return handlers::InfoValue{};
  }
  return *value;
}

}  // namespace

TEST(NvecdClientShapeTest, ServerInfoMembersMatchInfoKeys) {
  // Every INFO row outside the Cache section, which CacheStatistics mirrors.
  std::set<std::string_view> rendered_keys;
  for (const auto& field : handlers::kInfoFields) {
    if (field.section != handlers::InfoSection::kCache && (field.surfaces & handlers::kOnInfo) != 0) {
      rendered_keys.insert(field.key);
    }
  }
  std::set<std::string_view> member_keys;
  size_t member_count = 0;
  for (const auto& field : detail::kServerInfoFields) {
    member_keys.insert(field.key);
    ++member_count;
  }
  EXPECT_EQ(member_keys, rendered_keys);
  EXPECT_EQ(member_count, member_keys.size()) << "two ServerInfo members hold the same INFO key";

  {
    const auto inputs = DistinctInputs(false);
    std::set<double> numbers;
    std::set<std::string> texts;
    size_t number_rows = 0;
    size_t text_rows = 0;
    for (const auto key : rendered_keys) {
      SCOPED_TRACE(std::string(key));
      const auto value = FieldValue(key, inputs);
      if (const auto* text = std::get_if<std::string>(&value)) {
        EXPECT_FALSE(text->empty());
        texts.insert(*text);
        ++text_rows;
      } else if (!std::holds_alternative<bool>(value)) {
        EXPECT_NE(AsNumber(value), 0.0);
        numbers.insert(AsNumber(value));
        ++number_rows;
      }
    }
    ASSERT_EQ(numbers.size(), number_rows) << "DistinctInputs gives two number rows the same value";
    ASSERT_EQ(texts.size(), text_rows) << "DistinctInputs gives two text rows the same value";
  }

  const auto first = DistinctInputs(false);
  const auto second = DistinctInputs(true);
  CannedResponseServer server({RenderInfo(first), RenderInfo(second)});
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());
  for (const auto* inputs : {&first, &second}) {
    const auto info = client.Info();
    ASSERT_TRUE(info) << info.error().message();
    for (const auto& field : detail::kServerInfoFields) {
      SCOPED_TRACE(std::string(field.key));
      const auto row = FieldValue(field.key, *inputs);
      std::visit([&](auto member) { ExpectHolds((*info).*member, row); }, field.member);
    }
  }
  client.Disconnect();
}

TEST(NvecdClientShapeTest, ServerInfoRowsThatCanBeMissingReadAsUnset) {
  auto inputs = DistinctInputs(false);
  inputs.process.reset();
  inputs.system.reset();

  CannedResponseServer server({RenderInfo(inputs)});
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());
  const auto info = client.Info();
  ASSERT_TRUE(info) << info.error().message();

  size_t missing = 0;
  for (const auto& field : detail::kServerInfoFields) {
    SCOPED_TRACE(std::string(field.key));
    const handlers::InfoField* row = handlers::FindInfoField(field.key);
    ASSERT_NE(row, nullptr);
    if (row->get(inputs)) {
      continue;
    }
    ++missing;
    std::visit(
        [&](auto member) {
          const auto& value = (*info).*member;
          if constexpr (std::is_same_v<std::decay_t<decltype(value)>, std::optional<uint64_t>> ||
                        std::is_same_v<std::decay_t<decltype(value)>, std::optional<double>> ||
                        std::is_same_v<std::decay_t<decltype(value)>, std::optional<std::string>>) {
            EXPECT_FALSE(value.has_value());
          } else {
            ADD_FAILURE() << "a row that can be missing is held by a member that cannot be unset";
          }
        },
        field.member);
  }
  EXPECT_EQ(missing, 9U) << "the process_* and *system_memory* rows";
  EXPECT_EQ(info->memory_health, MemoryHealth::kWarning);
  client.Disconnect();
}

TEST(NvecdClientShapeTest, ServerInfoValueThatDoesNotReadIsAProtocolError) {
  const std::vector<std::string> unreadable = {
      "uptime_seconds: 12x",
      "memory_limited: 2",
      "system_memory_usage_ratio: high",
      "role: leader",
      "replication_handover_state: in-progress",
      "memory_health: HEALTHY",
  };
  std::vector<std::string> replies;
  for (const auto& line : unreadable) {
    replies.push_back("OK INFO\r\n# Server\r\nversion: 1.0\r\n" + line + "\r\nEND\r\n");
  }
  // Comment lines, unknown keys and an empty text value are read.
  replies.push_back("OK INFO\r\n# Server\r\nversion: 1.0\r\nnot_a_key: zz\r\nreplication_source: \r\nEND\r\n");
  CannedResponseServer server(replies);
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());
  for (const auto& line : unreadable) {
    SCOPED_TRACE(line);
    const auto info = client.Info();
    ASSERT_FALSE(info);
    EXPECT_EQ(info.error().code(), ErrorCode::kProtocolError);
    EXPECT_EQ(info.error().message(), "Unexpected INFO response format");
  }
  const auto info = client.Info();
  ASSERT_TRUE(info) << info.error().message();
  EXPECT_EQ(info->version, "1.0");
  EXPECT_EQ(info->replication_source, "");
  client.Disconnect();

  // The framing is checked as for DUMP STATUS and CACHE STATS.
  for (const std::string reply : {"OK CACHE_STATS\r\nversion: 1.0\r\nEND\r\n", "OK INFO\r\nversion: 1.0\r\n",
                                  "OK INFO\r\nversion 1.0\r\nEND\r\n"}) {
    SCOPED_TRACE(reply);
    const auto parsed = detail::ParseServerInfo(reply);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code(), ErrorCode::kProtocolError);
    EXPECT_EQ(parsed.error().message(), "Unexpected INFO response format");
  }
}

namespace {

/**
 * @brief Every word of a server closed set reads, through @p parse, as the enumerator the word maps to
 *
 * A word the server adds without the client fails here, and so does a word @p client_table reads that the
 * server never writes; the parsed enumerators must also be distinct and cover every enumerator the client names.
 */
template <typename Enum, size_t N, size_t M, typename Parse>
void ExpectEveryServerWordReads(const std::array<std::string_view, N>& server_words,
                                const detail::WordValue<Enum> (&client_table)[M],  // NOLINT(*-avoid-c-arrays)
                                const std::vector<EnumWord<Enum>>& client_words, Parse parse) {
  std::set<Enum> seen;
  for (const auto word : server_words) {
    SCOPED_TRACE(std::string(word));
    const std::optional<Enum> value = parse(std::string(word));
    ASSERT_TRUE(value.has_value()) << "the client does not read the server word " << word;
    EXPECT_EQ(WordOf(*value, client_words), word);
    seen.insert(*value);
  }
  EXPECT_EQ(seen.size(), server_words.size()) << "two server words read as one enumerator";
  EXPECT_EQ(seen.size(), client_words.size()) << "a client enumerator has no server word";
  for (const auto& entry : client_table) {
    SCOPED_TRACE(std::string(entry.word));
    EXPECT_NE(std::find(server_words.begin(), server_words.end(), entry.word), server_words.end())
        << "the client reads a word the server never writes";
    EXPECT_EQ(WordOf(entry.value, client_words), entry.word);
  }
  EXPECT_EQ(M, client_words.size()) << "the client table and the client enumerators differ in size";
}

}  // namespace

TEST(NvecdClientShapeTest, ServerInfoClosedSetsReadEveryServerWord) {
  // Every server word, through the row the server renders for it.
  auto inputs = DistinctInputs(false);
  const auto parse = [&inputs]() { return detail::ParseServerInfo(RenderInfo(inputs)); };
  ExpectEveryServerWordReads(replication::kRoleWords, detail::kReplicationRoles, RoleWords(),
                             [&](const std::string& word) -> std::optional<ReplicationRole> {
                               inputs.replication.role = word;
                               const auto info = parse();
                               return info ? std::optional(info->role) : std::nullopt;
                             });
  ExpectEveryServerWordReads(replication::kHandoverWords, detail::kHandoverStates, HandoverWords(),
                             [&](const std::string& word) -> std::optional<HandoverState> {
                               inputs.replication.replication_handover_state = word;
                               const auto info = parse();
                               return info ? std::optional(info->replication_handover_state) : std::nullopt;
                             });
  ExpectEveryServerWordReads(utils::kMemoryHealthWords, detail::kMemoryHealths, HealthWords(),
                             [&](const std::string& word) -> std::optional<MemoryHealth> {
                               inputs.memory_health = word;
                               const auto info = parse();
                               return info ? std::optional(info->memory_health) : std::nullopt;
                             });
}

TEST(NvecdClientShapeTest, CacheStatisticsMembersMatchCacheStatsKeys) {
  std::set<std::string_view> rendered_keys;
  for (const auto& field : handlers::kInfoFields) {
    if ((field.surfaces & handlers::kOnCacheStats) != 0) {
      rendered_keys.insert(field.key);
    }
  }
  std::set<std::string_view> member_keys;
  size_t member_count = 0;
  for (const auto& field : detail::kCacheStatisticsFields) {
    member_keys.insert(field.key);
    ++member_count;
  }
  EXPECT_EQ(member_keys, rendered_keys);
  EXPECT_EQ(member_count, member_keys.size()) << "two CacheStatistics members hold the same CACHE STATS key";

  const auto inputs = DistinctInputs(false);
  const std::string reply = "OK CACHE_STATS\n" +
                            handlers::FormatInfoRows(handlers::InfoSection::kCache, handlers::kOnCacheStats, inputs) +
                            "END\r\n";
  CannedResponseServer server({reply});
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());
  const auto stats = client.GetCacheStatistics();
  ASSERT_TRUE(stats) << stats.error().message();
  for (const auto& field : detail::kCacheStatisticsFields) {
    SCOPED_TRACE(std::string(field.key));
    const auto row = FieldValue(field.key, inputs);
    std::visit([&](auto member) { ExpectHolds((*stats).*member, row); }, field.member);
  }
  client.Disconnect();
}

TEST(NvecdClientShapeTest, PaddingIsTrimmedFromNumbersFlagsAndWordsButNotTexts) {
  // A trailing space or tab pads a number, flag or closed-set word; a text is kept as sent. A doubled CR is
  // dropped everywhere.
  const std::string pad = " \t\r\r\n";

  const auto info = detail::ParseServerInfo("OK INFO\r\ntotal_commands_processed: 5" + pad + "memory_limited: 1" + pad +
                                            "memory_health: warning" + pad + "version: 1.0 \r\r\nEND\r\n");
  ASSERT_TRUE(info) << info.error().message();
  EXPECT_EQ(info->total_commands_processed, 5U);
  EXPECT_TRUE(info->memory_limited);
  EXPECT_EQ(info->memory_health, MemoryHealth::kWarning);
  EXPECT_EQ(info->version, "1.0 ");

  const auto stats =
      detail::ParseCacheStatistics("OK CACHE_STATS\r\ncache_hits: 5" + pad + "cache_enabled: 1" + pad + "END\r\n");
  ASSERT_TRUE(stats) << stats.error().message();
  EXPECT_EQ(stats->cache_hits, 5U);
  EXPECT_TRUE(stats->cache_enabled);

  const auto dump = detail::ParseDumpStatus("OK DUMP_STATUS\r\nstatus: idle" + pad + "pid: 5" + pad +
                                            "filepath: /tmp/a.dmp \r\r\nEND\r\n");
  ASSERT_TRUE(dump) << dump.error().message();
  EXPECT_EQ(dump->status, DumpState::kIdle);
  EXPECT_EQ(dump->pid, 5U);
  EXPECT_EQ(dump->filepath, "/tmp/a.dmp ");

  const auto search =
      detail::ParseSearchReply("OK RESULTS 1\r\nitem 0.9\r\n# DEBUG 4\r\nmode: fusion \r\r\nquery_time_us: 5" + pad +
                               "candidates: 5" + pad + "results: 5" + pad + "END\r\n");
  ASSERT_TRUE(search) << search.error().message();
  ASSERT_TRUE(search->debug.has_value());
  EXPECT_EQ(search->debug->mode, "fusion ");
  EXPECT_EQ(search->debug->query_time_us, 5U);
}

TEST(NvecdClientShapeTest, DebugInfoMembersMatchDebugBlockKeys) {
  const std::string block = handlers::FormatSimDebugBlock("fusion", 1.5, 7, 3);

  std::set<std::string> keys;
  std::istringstream lines(block);
  std::string line;
  std::getline(lines, line);
  while (std::getline(lines, line)) {
    keys.insert(line.substr(0, line.find(':')));
  }
  std::set<std::string> member_keys;
  for (const auto& field : detail::kDebugInfoFields) {
    member_keys.insert(std::string(field.key));
  }
  EXPECT_EQ(member_keys, keys);
  EXPECT_EQ(member_keys.size(), std::size(detail::kDebugInfoFields)) << "two DebugInfo members hold the same key";

  CannedResponseServer server({"OK RESULTS 1\r\nitem 0.9\r\n" + block + "END\r\n"});
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());
  const auto result = client.Sim("item", 1, SearchMode::kFusion);
  ASSERT_TRUE(result) << result.error().message();
  ASSERT_TRUE(result->debug.has_value());
  const std::map<std::string_view, std::string> rendered = {
      {"mode", "fusion"}, {"query_time_us", "1500"}, {"candidates", "7"}, {"results", "3"}};
  for (const auto& field : detail::kDebugInfoFields) {
    SCOPED_TRACE(std::string(field.key));
    std::visit(
        [&](auto member) {
          const auto& value = (*result->debug).*member;
          if constexpr (std::is_same_v<std::decay_t<decltype(value)>, std::string>) {
            EXPECT_EQ(value, rendered.at(field.key));
          } else {
            EXPECT_EQ(std::to_string(value), rendered.at(field.key));
          }
        },
        field.member);
  }
  client.Disconnect();
}

TEST(NvecdClientShapeTest, DumpStatusKeysMatchTheRenderer) {
  // HandleDumpStatus reads a forked writer's state, so its keys are read from the source.
  std::ifstream source(NVECD_DUMP_HANDLER_SOURCE);
  ASSERT_TRUE(source.is_open()) << NVECD_DUMP_HANDLER_SOURCE;
  std::stringstream text;
  text << source.rdbuf();
  const std::string all = text.str();
  const size_t begin = all.find("HandleDumpStatus(");
  ASSERT_NE(begin, std::string::npos);
  const size_t end = all.find("\n}\n", begin);
  ASSERT_NE(end, std::string::npos);
  const std::string body = all.substr(begin, end - begin);

  std::set<std::string> keys;
  const std::regex key_literal(R"re("(?:\\r\\n)?([a-z_]+): )re");
  for (auto it = std::sregex_iterator(body.begin(), body.end(), key_literal); it != std::sregex_iterator(); ++it) {
    keys.insert((*it)[1]);
  }
  std::set<std::string> member_keys;
  for (const auto& field : detail::kDumpStatusFields) {
    member_keys.insert(std::string(field.key));
  }
  EXPECT_EQ(member_keys, keys);
  EXPECT_EQ(member_keys.size(), std::size(detail::kDumpStatusFields)) << "two DumpStatus members hold the same key";

  ExpectEveryServerWordReads(storage::kSnapshotStatusWords, detail::kDumpStates, DumpStateWords(),
                             [](const std::string& word) -> std::optional<DumpState> {
                               const auto status =
                                   detail::ParseDumpStatus("OK DUMP_STATUS\r\nstatus: " + word + "\r\nEND\r\n");
                               return status ? std::optional(status->status) : std::nullopt;
                             });

  CannedResponseServer server({
      "OK DUMP_STATUS\r\nstatus: idle\r\nEND\r\n",
      "OK DUMP_STATUS\r\nstatus: in_progress\r\nfilepath: /tmp/a.dmp\r\npid: 42\r\nstart_time: 100\r\nEND\r\n",
      "OK DUMP_STATUS\r\nstatus: completed\r\nfilepath: /tmp/a.dmp\r\nstart_time: 100\r\nend_time: 200\r\n"
      "file_size: 4096\r\nEND\r\n",
      "OK DUMP_STATUS\r\nstatus: failed\r\nfilepath: /tmp/a.dmp\r\nstart_time: 100\r\nend_time: 200\r\n"
      "error: disk full\r\nEND\r\n",
      "OK DUMP_STATUS\r\nstatus: paused\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());

  const auto idle = client.GetDumpStatus();
  ASSERT_TRUE(idle) << idle.error().message();
  EXPECT_EQ(idle->status, DumpState::kIdle);
  EXPECT_FALSE(idle->filepath.has_value());
  EXPECT_FALSE(idle->error.has_value());

  const auto running = client.GetDumpStatus();
  ASSERT_TRUE(running) << running.error().message();
  EXPECT_EQ(running->status, DumpState::kInProgress);
  EXPECT_EQ(running->filepath, "/tmp/a.dmp");
  EXPECT_EQ(running->pid, 42U);
  EXPECT_EQ(running->start_time, 100U);

  const auto completed = client.GetDumpStatus();
  ASSERT_TRUE(completed) << completed.error().message();
  EXPECT_EQ(completed->status, DumpState::kCompleted);
  EXPECT_EQ(completed->end_time, 200U);
  EXPECT_EQ(completed->file_size, 4096U);

  const auto failed = client.GetDumpStatus();
  ASSERT_TRUE(failed) << failed.error().message();
  EXPECT_EQ(failed->status, DumpState::kFailed);
  EXPECT_EQ(failed->error, "disk full");

  const auto unknown = client.GetDumpStatus();
  ASSERT_FALSE(unknown);
  EXPECT_EQ(unknown.error().code(), ErrorCode::kProtocolError);
  client.Disconnect();
}

TEST(NvecdClientShapeTest, ExplainRowsAreTyped) {
  CannedResponseServer server({
      "OK RESULTS 2\r\nitem 0.9\r\nother 0.5\r\n# EXPLAIN 2\r\n"
      "item event_score=12.5 event_score_normalized=0.75 vector_score=0.8 vector_score_normalized=0.5 "
      "event_weight=0.4 vector_weight=0.6 seeds=a|\"b|c\"\r\n"
      "other vector_score=0.5 event_weight=0 vector_weight=1\r\nEND\r\n",
      "OK RESULTS 1\r\nitem 0.9\r\n# EXPLAIN 1\r\nitem event_score=oops\r\nEND\r\n",
  });
  ASSERT_GT(server.Port(), 0);
  NvecdClient client(CannedConfig(server));
  ASSERT_TRUE(client.Connect());

  RecOptions options;
  options.explain = true;
  const auto result = client.Rec("ctx", 2, SearchMode::kFusion, options);
  ASSERT_TRUE(result) << result.error().message();
  ASSERT_EQ(result->explain.size(), 2U);
  const Explain& first = result->explain[0];
  EXPECT_EQ(first.id, "item");
  EXPECT_EQ(first.event_score, 12.5F);
  EXPECT_EQ(first.event_score_normalized, 0.75F);
  EXPECT_EQ(first.vector_score, 0.8F);
  EXPECT_EQ(first.vector_score_normalized, 0.5F);
  EXPECT_FLOAT_EQ(first.event_weight, 0.4F);
  EXPECT_FLOAT_EQ(first.vector_weight, 0.6F);
  EXPECT_EQ(first.seeds, (std::vector<std::string>{"a", "b|c"}));
  const Explain& second = result->explain[1];
  EXPECT_EQ(second.id, "other");
  EXPECT_FALSE(second.event_score.has_value());
  EXPECT_EQ(second.vector_score, 0.5F);
  EXPECT_TRUE(second.seeds.empty());

  const auto malformed = client.Rec("ctx", 1, SearchMode::kFusion, options);
  ASSERT_FALSE(malformed);
  EXPECT_EQ(malformed.error().code(), ErrorCode::kProtocolError);
  client.Disconnect();
}
